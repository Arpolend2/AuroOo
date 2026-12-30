#include "nextcloudclient.h"
#include "sharedsnapshot.h"
#include "tokenstore.h"

#include <QDesktopServices>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QNetworkReply>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>

class MockReply : public QNetworkReply
{
public:
    MockReply(const QNetworkRequest &request, int status, const QByteArray &body,
              bool hold, bool unknownLength, const QByteArray &etag, QObject *parent)
        : QNetworkReply(parent), m_body(body), m_offset(0), m_done(false)
    {
        setRequest(request);
        setUrl(request.url());
        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, status);
        if (!etag.isEmpty())
            setRawHeader("ETag", etag);
        if (status == 0)
            setError(QNetworkReply::ConnectionRefusedError, QStringLiteral("Offline"));
        else if (status == 401 || status == 403)
            setError(QNetworkReply::AuthenticationRequiredError, QStringLiteral("Unauthorized"));
        open(QIODevice::ReadOnly | QIODevice::Unbuffered);
        QTimer::singleShot(0, this, [this, hold, status, unknownLength]() {
            if (m_done)
                return;
            emit readyRead();
            if (m_done)
                return;
            if (status == 200)
                emit downloadProgress(m_body.size(),
                                      unknownLength ? -1 : (hold ? m_body.size() * 2 : m_body.size()));
            if (!hold) {
                m_done = true;
                emit finished();
            }
        });
    }

    void abort() override
    {
        if (m_done)
            return;
        m_done = true;
        setError(QNetworkReply::OperationCanceledError, QStringLiteral("Cancelled"));
        emit finished();
    }
    void complete()
    {
        if (!m_done) {
            m_done = true;
            emit finished();
        }
    }
    qint64 bytesAvailable() const override
    {
        return m_body.size() - m_offset + QNetworkReply::bytesAvailable();
    }

protected:
    qint64 readData(char *data, qint64 size) override
    {
        const qint64 count = qMin(size, qint64(m_body.size()) - m_offset);
        if (count <= 0)
            return -1;
        memcpy(data, m_body.constData() + m_offset, size_t(count));
        m_offset += count;
        return count;
    }

private:
    QByteArray m_body;
    qint64 m_offset;
    bool m_done;
};

class MockNetwork : public QNetworkAccessManager
{
public:
    int status = 200;
    int revokeStatus = 200;
    int mutationStatus = 204;
    int uploadStatus = 201;
    int mkdirStatus = 201;
    int quotaStatus = 200;
    QByteArray quotaBody;
    bool foreignPoll = false;
    QString principalUserId = QStringLiteral("alice");
    QList<QUrl> urls;
    QList<QByteArray> authorizations;
    QList<Operation> operations;
    QByteArray listingBody;
    QHash<QString, QByteArray> listingBodies;
    QHash<QString, QByteArray> listingBodiesAfterDelete;
    QHash<QString, int> mutationStatuses;
    bool hasSuccessfulDelete = false;
    QHash<QString, QByteArray> downloads;
    QSet<QString> heldPaths;
    QSet<QString> unknownLengthPaths;
    QHash<QString, QByteArray> etags;
    QList<QByteArray> conditions;
    QList<QByteArray> matchConditions;
    QList<QByteArray> customVerbs;
    QList<QByteArray> destinations;
    QList<QByteArray> overwriteHeaders;
    QList<QByteArray> ocsHeaders;
    QByteArray uploadedBody;
    QHash<QString, MockReply *> heldReplies;

protected:
    QNetworkReply *createRequest(Operation operation, const QNetworkRequest &request,
                                 QIODevice *outgoingData) override
    {
        urls.append(request.url());
        authorizations.append(request.rawHeader("Authorization"));
        operations.append(operation);
        conditions.append(request.rawHeader("If-None-Match"));
        matchConditions.append(request.rawHeader("If-Match"));
        customVerbs.append(request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray());
        destinations.append(request.rawHeader("Destination"));
        overwriteHeaders.append(request.rawHeader("Overwrite"));
        ocsHeaders.append(request.rawHeader("OCS-APIRequest"));
        const QString path = request.url().path();
        const QByteArray customVerb =
            request.attribute(QNetworkRequest::CustomVerbAttribute).toByteArray();
        QByteArray body;
        int response = status;
        if (path.endsWith(QStringLiteral("/ocs/v1.php/cloud/users/alice"))) {
            response = quotaStatus;
            body = quotaBody;
        } else if (operation == PutOperation) {
            response = uploadStatus;
            if (outgoingData)
                uploadedBody = outgoingData->readAll();
        } else if (customVerb == "MKCOL") {
            response = mkdirStatus;
        } else if (customVerb == "DELETE" || customVerb == "MOVE") {
            response = mutationStatuses.value(path, mutationStatus);
            if (customVerb == "DELETE" && (response == 200 || response == 204))
                hasSuccessfulDelete = true;
        } else if (path.endsWith(QStringLiteral("/index.php/login/v2"))) {
            response = 200;
            body = foreignPoll
                ? R"({"poll":{"endpoint":"https://other.example.test/poll","token":"poll-secret"},"login":"https://cloud.example.test/nextcloud/login/v2/flow/grant"})"
                : R"({"poll":{"endpoint":"https://cloud.example.test/nextcloud/login/v2/poll","token":"poll-secret"},"login":"https://cloud.example.test/nextcloud/login/v2/flow/grant"})";
        } else if (path.endsWith(QStringLiteral("/login/v2/poll"))) {
            response = 200;
            body = R"({"server":"https://cloud.example.test/nextcloud","loginName":"alice","appPassword":"dedicated-token"})";
        } else if (path.endsWith(QStringLiteral("/ocs/v2.php/core/apppassword"))) {
            response = revokeStatus;
            body = R"(<ocs><meta><status>ok</status><statuscode>200</statuscode></meta><data/></ocs>)";
        } else if (status == 200 && path.endsWith(QStringLiteral("/remote.php/dav/"))) {
            response = 207;
            body = QByteArray(R"(<d:multistatus xmlns:d="DAV:"><d:response><d:propstat><d:prop><d:current-user-principal><d:href>/nextcloud/remote.php/dav/principals/users/)")
                + principalUserId.toUtf8()
                + R"(/</d:href></d:current-user-principal></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        } else if (status == 200 && operation == GetOperation && downloads.contains(path)) {
            if (!etags.value(path).isEmpty()
                && request.rawHeader("If-None-Match") == etags.value(path)) {
                response = 304;
            } else {
                response = 200;
                body = downloads.value(path);
            }
        } else if (status == 200) {
            response = 207;
            body = hasSuccessfulDelete && listingBodiesAfterDelete.contains(path)
                ? listingBodiesAfterDelete.value(path)
                : listingBodies.contains(path) ? listingBodies.value(path)
                : listingBody.isEmpty()
                ? R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)"
                : listingBody;
        }
        MockReply *reply = new MockReply(request, response, body, heldPaths.contains(path),
                                         unknownLengthPaths.contains(path), etags.value(path), this);
        if (heldPaths.contains(path))
            heldReplies.insert(path, reply);
        return reply;
    }
};

class TokenLoginTests : public QObject
{
    Q_OBJECT

public slots:
    void open(const QUrl &url) { opened.append(url); }

private:
    QList<QUrl> opened;

    void prepareSync(NextcloudClient &client, const QString &cacheRoot)
    {
        client.m_davUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/");
        client.m_collectionUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/files/alice/");
        client.m_authorizationHeader = "Basic dGVzdA==";
        QVERIFY(client.selectAccount());
        client.m_cacheRoot = cacheRoot;
        QVERIFY(QDir().mkpath(cacheRoot));
        QSettings().setValue(client.accountSetting("offline/pins"),
                             QVariantMap{{QStringLiteral("folder"), true}});
        client.setPersistentFeaturesAvailable(true);
        client.setAuthenticated(true);
    }

private slots:
    void init()
    {
        opened.clear();
        QSettings().clear();
        NextcloudClient client;
        QString error;
        QVERIFY(TokenStore(client.tokenDirectory()).remove(&error));
    }

    void initTestCase()
    {
        QCoreApplication::setOrganizationName(QStringLiteral("NextcloudFilesTests"));
        QCoreApplication::setApplicationName(QStringLiteral("TokenLoginTests"));
    }

    void sharedScanBuildsPreviewWithoutWriting()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/new.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        QCOMPARE(client.sharedSyncChanges().size(), 1);
        const QVariantMap change = client.sharedSyncChanges().first().toMap();
        QCOMPARE(change.value(QStringLiteral("path")).toString(), QStringLiteral("new.txt"));
        QCOMPARE(change.value(QStringLiteral("action")).toString(),
                 QStringLiteral("create-placeholder"));
        QVERIFY(!QFileInfo::exists(client.m_sharedRoot));
    }

    void confirmedSharedAdditionCreatesPlaceholder()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/new.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        QVERIFY(!QFileInfo::exists(client.m_sharedRoot));
        client.confirmSharedSync();
        const QString placeholder = QDir(client.m_sharedRoot).filePath(QStringLiteral("new.txt.aurooo"));
        QTRY_VERIFY(QFileInfo::exists(placeholder));
        QTRY_VERIFY(!client.m_sharedApplyPending);
        SharedState::State state;
        QString error;
        QCOMPARE(SharedState::load(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                   client.m_accountId, &state, &error), SharedState::Loaded);
        QCOMPARE(state.files.value(QStringLiteral("new.txt")).etag, QByteArray("\"v1\""));
        QVERIFY(!state.files.value(QStringLiteral("new.txt")).materialized);

        QFile marker(placeholder);
        QVERIFY(marker.open(QIODevice::ReadOnly));
        const QByteArray originalMarker = marker.readAll();
        marker.close();
        network.listingBody.replace("\"v1\"", "\"v2\"");
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 2);
        QCOMPARE(client.sharedSyncChanges().first().toMap().value(QStringLiteral("action")).toString(),
                 QStringLiteral("update-placeholder"));
        client.confirmSharedSync();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QCOMPARE(SharedState::load(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                   client.m_accountId, &state, &error), SharedState::Loaded);
        QCOMPARE(state.files.value(QStringLiteral("new.txt")).etag, QByteArray("\"v2\""));
        QVERIFY(marker.open(QIODevice::ReadOnly));
        QCOMPARE(marker.readAll(), originalMarker);
    }

    void legacyCacheCleanupPreservesAccountData()
    {
        QTemporaryDir root;
        NextcloudClient client;
        client.m_cacheRoot = root.path();
        client.m_accountId = QStringLiteral("cleanup-test");
        const QVariantMap pins{{QStringLiteral("keep.txt"), false}};
        QSettings().setValue(client.accountSetting("offline/pins"), pins);
        QVERIFY(QDir().mkpath(QDir(root.path()).filePath(QStringLiteral("files"))));
        QVERIFY(QDir().mkpath(QDir(root.path()).filePath(QStringLiteral("opened"))));
        QVERIFY(QDir().mkpath(QDir(root.path()).filePath(QStringLiteral("shared-recovery"))));
        const QStringList paths = {
            QStringLiteral("files/old.txt"), QStringLiteral("opened/old.txt"),
            QStringLiteral("manifest.json"), QStringLiteral("opened.json"),
            QStringLiteral("shared-state.json"), QStringLiteral("directories.json"),
            QStringLiteral("shared-recovery/saved.txt")
        };
        for (const QString &path : paths) {
            QFile file(QDir(root.path()).filePath(path));
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write("data"), qint64(4));
        }
        QString error;
        QVERIFY2(client.purgeLegacyFileCache(&error), qPrintable(error));
        for (int i = 0; i < paths.size(); ++i)
            QCOMPARE(QFileInfo::exists(QDir(root.path()).filePath(paths.at(i))), i >= 4);
        QCOMPARE(QSettings().value(client.accountSetting("offline/pins")).toMap(), pins);
        QVERIFY2(client.purgeLegacyFileCache(&error), qPrintable(error));
    }

    void legacyCacheCleanupRefusesSymlinkDirectory()
    {
        QTemporaryDir root;
        QTemporaryDir outside;
        NextcloudClient client;
        client.m_cacheRoot = root.path();
        QFile external(QDir(outside.path()).filePath(QStringLiteral("keep.txt")));
        QVERIFY(external.open(QIODevice::WriteOnly));
        external.close();
        QVERIFY(QFile::link(outside.path(), QDir(root.path()).filePath(QStringLiteral("files"))));
        QString error;
        QVERIFY(!client.purgeLegacyFileCache(&error));
        QVERIFY(!error.isEmpty());
        QVERIFY(QFileInfo::exists(external.fileName()));
    }

    void openingNewFileUsesSharedFolder()
    {
        QTemporaryDir root;
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.downloads.insert(url, QByteArray("content"));
        network.etags.insert(url, QByteArray("\"v1\""));
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QDesktopServices::setUrlHandler(QStringLiteral("file"), this, "open");
        client.openFile(QStringLiteral("file.txt"), QStringLiteral("file.txt"));
        QTRY_COMPARE(review.count(), 1);
        QVERIFY(opened.isEmpty());
        client.confirmSharedSync();
        QTRY_COMPARE(opened.size(), 1);
        QCOMPARE(opened.first().toLocalFile(), QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt")));
        QFile result(opened.first().toLocalFile());
        QVERIFY(result.open(QIODevice::ReadOnly));
        QCOMPARE(result.readAll(), QByteArray("content"));
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    }

    void opensPreviouslyDownloadedSharedFileOffline()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("edited offline"), qint64(14));
        local.close();
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("earlier", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("file.txt"), baseline);
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error));
        client.setRestoreOffline(true);
        QDesktopServices::setUrlHandler(QStringLiteral("file"), this, "open");
        client.openFile(QStringLiteral("file.txt"), QStringLiteral("file.txt"));
        QCOMPARE(opened.size(), 1);
        QCOMPARE(opened.first().toLocalFile(), local.fileName());
        QVERIFY(network.urls.isEmpty());
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    }

    void pinnedFileMaterializesInSharedFolder_data()
    {
        QTest::addColumn<bool>("hasPlaceholder");
        QTest::newRow("new pinned file") << false;
        QTest::newRow("existing placeholder") << true;
    }

    void pinnedFileMaterializesInSharedFolder()
    {
        QFETCH(bool, hasPlaceholder);
        QTemporaryDir root;
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.downloads.insert(url, QByteArray("content"));
        network.etags.insert(url, QByteArray("\"v1\""));
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QSettings().setValue(client.accountSetting("offline/pins"),
                             QVariantMap{{QStringLiteral("file.txt"), false}});
        QSettings().setValue(client.accountSetting("offline/pinsDirty"), true);
        QSettings().setValue(client.accountSetting("offline/pinRevision"), 1);
        SharedState::State state;
        QString error;
        if (hasPlaceholder) {
            SyncPlanner::Baseline baseline;
            baseline.etag = "\"v1\"";
            QVERIFY(SharedSnapshot::createPlaceholder(client.m_sharedRoot, client.m_accountId,
                    QStringLiteral("file.txt"), client.m_cacheRoot, &baseline.hash, &error));
            state.files.insert(QStringLiteral("file.txt"), baseline);
        }
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QVERIFY(SharedState::save(statePath, client.m_accountId, state, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        QCOMPARE(client.sharedSyncChanges().first().toMap().value(QStringLiteral("action")).toString(),
                 hasPlaceholder ? QStringLiteral("download") : QStringLiteral("download-pinned"));
        QVERIFY(network.downloads.contains(url));
        QVERIFY(!network.operations.contains(QNetworkAccessManager::GetOperation));
        network.heldPaths.insert(url);
        client.confirmSharedSync();
        QTRY_VERIFY(network.heldReplies.contains(url));
        QVERIFY(client.syncing());
        network.heldReplies.value(url)->complete();
        QTRY_COMPARE(applied.count(), 1);
        QVERIFY(!client.syncing());
        QFile result(QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt")));
        QVERIFY(result.open(QIODevice::ReadOnly));
        QCOMPARE(result.readAll(), QByteArray("content"));
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &state, &error), SharedState::Loaded);
        QVERIFY(state.files.value(QStringLiteral("file.txt")).materialized);
        QVERIFY(client.offlineListSynced());
        QVERIFY(!QSettings().value(client.accountSetting("offline/pinsDirty")).toBool());
    }

    void pinChangesAfterReviewRequireAnotherReview()
    {
        QTemporaryDir root;
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        QSettings().setValue(client.accountSetting("offline/pins"),
                             QVariantMap{{QStringLiteral("file.txt"), false}});
        QSettings().setValue(client.accountSetting("offline/pinRevision"), 1);
        QSettings().setValue(client.accountSetting("offline/pinsDirty"), true);
        client.confirmSharedSync();
        QTRY_COMPARE(review.count(), 2);
        QVERIFY(!client.m_sharedApplyPending);
        QCOMPARE(client.sharedSyncChanges().first().toMap().value(QStringLiteral("action")).toString(),
                 QStringLiteral("download-pinned"));
        QVERIFY(!client.offlineListSynced());
        QVERIFY(!QFileInfo::exists(client.m_sharedRoot));
    }

    void pinnedFolderDownloadsFutureChildrenAfterReview()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString rootUrl = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        const QString folderUrl = rootUrl + QStringLiteral("folder/");
        network.listingBodies.insert(rootUrl,
            R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)");
        const QByteArray folderSelf = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>)";
        const QByteArray first = R"(<d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/first.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"first"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>)";
        const QByteArray second = R"(<d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/second.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"second"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>)";
        network.listingBodies.insert(folderUrl, folderSelf + first + "</d:multistatus>");
        network.downloads.insert(folderUrl + QStringLiteral("first.txt"), "one");
        network.downloads.insert(folderUrl + QStringLiteral("second.txt"), "two");
        network.etags.insert(folderUrl + QStringLiteral("first.txt"), "\"first\"");
        network.etags.insert(folderUrl + QStringLiteral("second.txt"), "\"second\"");
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        client.confirmSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        QFile firstFile(QDir(client.m_sharedRoot).filePath(QStringLiteral("folder/first.txt")));
        QVERIFY(firstFile.open(QIODevice::ReadOnly));
        QCOMPARE(firstFile.readAll(), QByteArray("one"));
        network.listingBodies[folderUrl] = folderSelf + first + second + "</d:multistatus>";
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 2);
        QVERIFY(!QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("folder/second.txt"))));
        client.confirmSharedSync();
        QTRY_COMPARE(applied.count(), 2);
        QFile secondFile(QDir(client.m_sharedRoot).filePath(QStringLiteral("folder/second.txt")));
        QVERIFY(secondFile.open(QIODevice::ReadOnly));
        QCOMPARE(secondFile.readAll(), QByteArray("two"));
    }

    void pinChangeWithoutFileChangesFinishesReconciliation()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QSettings().setValue(client.accountSetting("offline/pins"), QVariantMap());
        QSettings().setValue(client.accountSetting("offline/pinsDirty"), true);
        QSignalSpy scan(&client, &NextcloudClient::sharedScanChanged);
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy);
        QVERIFY(scan.count() > 0);
        QVERIFY(client.offlineListSynced());
        QVERIFY(!QSettings().value(client.accountSetting("offline/pinsDirty")).toBool());
    }

    void unpinningKeepsSharedFile()
    {
        QTemporaryDir root;
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("content"), qint64(7));
        local.close();
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("content", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("file.txt"), baseline);
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error));
        QSettings().setValue(client.accountSetting("offline/pins"),
                             QVariantMap{{QStringLiteral("file.txt"), false}});
        client.togglePin(QStringLiteral("file.txt"), false);
        client.m_pinReconcileTimer.stop();
        QVERIFY(!client.isPinned(QStringLiteral("file.txt")));
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy);
        QVERIFY(client.offlineListSynced());
        QVERIFY(local.open(QIODevice::ReadOnly));
        QCOMPARE(local.readAll(), QByteArray("content"));
    }

    void changedPlaceholderIsNotAdoptedAfterReview_data()
    {
        QTest::addColumn<bool>("remove");
        QTest::newRow("removed") << true;
        QTest::newRow("modified") << false;
    }

    void changedPlaceholderIsNotAdoptedAfterReview()
    {
        QFETCH(bool, remove);
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        SyncPlanner::Baseline baseline;
        baseline.etag = "\"v1\"";
        QString error;
        const QString path = QStringLiteral("file.txt");
        QVERIFY(SharedSnapshot::createPlaceholder(client.m_sharedRoot, client.m_accountId,
                                                  path, client.m_cacheRoot, &baseline.hash, &error));
        client.m_sharedBase.files.insert(path, baseline);
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QVERIFY(SharedState::save(statePath, client.m_accountId, client.m_sharedBase, &error));
        client.m_sharedPlan.append(SyncPlanner::Change{
            path, SyncPlanner::UpdatePlaceholder, QByteArray("\"v2\""), baseline.hash});
        QFile marker(QDir(client.m_sharedRoot).filePath(path + QStringLiteral(".aurooo")));
        if (remove) {
            QVERIFY(marker.remove());
        } else {
            QVERIFY(marker.open(QIODevice::WriteOnly | QIODevice::Append));
            QCOMPARE(marker.write("changed"), qint64(7));
            marker.close();
        }
        client.m_sharedApplyPending = true;
        client.applyReviewedSharedSync();
        QVERIFY(!client.m_sharedApplyPending);
        QVERIFY(!client.errorMessage().isEmpty());
        SharedState::State state;
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &state, &error), SharedState::Loaded);
        QCOMPARE(state.files.value(path).etag, QByteArray("\"v1\""));
        QCOMPARE(state.files.value(path).hash, baseline.hash);
    }

    void interruptedPlaceholderCreationCanBeAdopted()
    {
        QTemporaryDir root;
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QByteArray hash;
        QString error;
        QVERIFY(SharedSnapshot::createPlaceholder(client.m_sharedRoot, client.m_accountId,
                                                   QStringLiteral("file.txt"), client.m_cacheRoot, &hash, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        QCOMPARE(client.sharedSyncChanges().first().toMap().value(QStringLiteral("action")).toString(),
                 QStringLiteral("adopt-placeholder"));
        client.confirmSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        SharedState::State state;
        QCOMPARE(SharedState::load(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                   client.m_accountId, &state, &error), SharedState::Loaded);
        QCOMPARE(state.files.value(QStringLiteral("file.txt")).hash, hash);
        QCOMPARE(state.files.value(QStringLiteral("file.txt")).etag, QByteArray("\"v1\""));
    }

    void changedSharedReviewRequiresNewConfirmation()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/new.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        network.listingBody.replace("\"v1\"", "\"v2\"");
        client.confirmSharedSync();
        QTRY_COMPARE(review.count(), 2);
        QVERIFY(!client.m_sharedApplyPending);
        QVERIFY(!client.errorMessage().isEmpty());
        QVERIFY(!QFileInfo::exists(client.m_sharedRoot));
    }

    void confirmedLocalFoldersAreCreatedConditionallyOnServer()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(QDir(client.m_sharedRoot).filePath(QStringLiteral("folder/child"))));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        client.confirmSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        QList<QUrl> created;
        for (int i = 0; i < network.customVerbs.size(); ++i) {
            if (network.customVerbs.at(i) == "MKCOL") {
                QCOMPARE(network.conditions.at(i), QByteArray("*"));
                created.append(network.urls.at(i));
            }
        }
        QCOMPARE(created.size(), 2);
        QVERIFY(created.at(0).path().endsWith(QStringLiteral("/folder/")));
        QVERIFY(created.at(1).path().endsWith(QStringLiteral("/folder/child/")));
        SharedState::State state;
        QString error;
        QCOMPARE(SharedState::load(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                   client.m_accountId, &state, &error), SharedState::Loaded);
        QVERIFY(state.directories.contains(QStringLiteral("folder")));
        QVERIFY(state.directories.contains(QStringLiteral("folder/child")));
    }

    void remoteFolderCreationFailureDoesNotRemoveLocalFolder()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        network.mkdirStatus = 412;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        const QString folder = QDir(client.m_sharedRoot).filePath(QStringLiteral("folder"));
        QVERIFY(QDir().mkpath(folder));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        client.confirmSharedSync();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QCOMPARE(applied.count(), 0);
        QVERIFY(client.errorMessage().contains(QStringLiteral("412")));
        QVERIFY(QFileInfo(folder).isDir());
    }

    void confirmedNewLocalFileUploadsConditionally()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        const QString remotePath = QStringLiteral("/nextcloud/remote.php/dav/files/alice/new.txt");
        network.etags.insert(remotePath, "\"new-version\"");
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("new.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("my content"), qint64(10));
        local.close();
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        QCOMPARE(client.sharedSyncChanges().first().toMap().value(QStringLiteral("action")).toString(),
                 QStringLiteral("upload"));
        client.confirmSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        const int upload = network.operations.lastIndexOf(QNetworkAccessManager::PutOperation);
        QVERIFY(upload >= 0);
        QCOMPARE(network.conditions.at(upload), QByteArray("*"));
        QVERIFY(network.matchConditions.at(upload).isEmpty());
        QCOMPARE(network.uploadedBody, QByteArray("my content"));
        SharedState::State state;
        QString error;
        QCOMPARE(SharedState::load(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                   client.m_accountId, &state, &error), SharedState::Loaded);
        QVERIFY(state.files.value(QStringLiteral("new.txt")).materialized);
        QCOMPARE(state.files.value(QStringLiteral("new.txt")).etag, QByteArray("\"new-version\""));
    }

    void uploadWithoutVersionLeavesLocalFileAndReportsConflict()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("new.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("my content"), qint64(10));
        local.close();
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        client.confirmSharedSync();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QCOMPARE(applied.count(), 0);
        QVERIFY(!client.errorMessage().isEmpty());
        QVERIFY(local.open(QIODevice::ReadOnly));
        QCOMPARE(local.readAll(), QByteArray("my content"));
        QVERIFY(!QFileInfo::exists(QDir(client.m_cacheRoot).filePath(
            QStringLiteral("shared-state.json"))));
    }

    void confirmedChangedFileUploadsWithItsReviewedVersion()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        const QString remotePath = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.etags.insert(remotePath, "\"v2\"");
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("new"), qint64(3));
        local.close();
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("file.txt"), baseline);
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        client.confirmSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        const int upload = network.operations.lastIndexOf(QNetworkAccessManager::PutOperation);
        QVERIFY(upload >= 0);
        QCOMPARE(network.matchConditions.at(upload), QByteArray("\"v1\""));
        QVERIFY(network.conditions.at(upload).isEmpty());
        QCOMPARE(network.uploadedBody, QByteArray("new"));
        QCOMPARE(SharedState::load(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                   client.m_accountId, &state, &error), SharedState::Loaded);
        QCOMPARE(state.files.value(QStringLiteral("file.txt")).etag, QByteArray("\"v2\""));
        QCOMPARE(state.files.value(QStringLiteral("file.txt")).hash,
                 QCryptographicHash::hash("new", QCryptographicHash::Sha256).toHex());
    }

    void changedLocalFileIsNotUploadedAfterReview()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("new.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("original"), qint64(8));
        local.close();
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        const QString rootPath = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        network.heldPaths.insert(rootPath);
        client.confirmSharedSync();
        QVERIFY(network.heldReplies.contains(rootPath));
        QVERIFY(local.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(local.write("changed"), qint64(7));
        local.close();
        network.heldReplies.value(rootPath)->complete();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QVERIFY(!network.operations.contains(QNetworkAccessManager::PutOperation));
        QVERIFY(!client.errorMessage().isEmpty());
    }

    void previewCannotInterruptAnApplyingUpload()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        const QString path = QStringLiteral("/nextcloud/remote.php/dav/files/alice/new.txt");
        network.etags.insert(path, "\"v1\"");
        network.heldPaths.insert(path);
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("new.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("contents"), qint64(8));
        local.close();
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        client.confirmSharedSync();
        QTRY_VERIFY(network.heldReplies.contains(path));
        QVERIFY(client.m_sharedApplyPending);
        client.previewSharedSync();
        QVERIFY(client.m_sharedApplyPending);
        QVERIFY(client.m_sharedApplyLock);
        network.heldReplies.value(path)->complete();
        QTRY_COMPARE(applied.count(), 1);
        QVERIFY(!client.m_sharedApplyPending);
        QVERIFY(client.errorMessage().isEmpty());
    }

    void confirmedMissingLocalFileDeletesOnlyReviewedRemoteVersion_data()
    {
        QTest::addColumn<int>("status");
        QTest::newRow("accepted") << 204;
        QTest::newRow("precondition failed") << 412;
    }

    void confirmedMissingRemoteFileMovesLocalCopyToRecovery()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("old"), qint64(3));
        local.close();
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("file.txt"), baseline);
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QString error;
        QVERIFY2(SharedState::save(statePath, client.m_accountId, state, &error), qPrintable(error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        QCOMPARE(client.sharedSyncChanges().first().toMap().value(QStringLiteral("action")).toString(),
                 QStringLiteral("delete-local"));
        QVERIFY(local.exists());
        client.confirmSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        QVERIFY(!local.exists());
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &state, &error), SharedState::Loaded);
        QVERIFY(!state.files.contains(QStringLiteral("file.txt")));
        const QDir recovery(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-recovery")));
        const QStringList backups = recovery.entryList(QDir::Files | QDir::NoDotAndDotDot);
        QCOMPARE(backups.size(), 1);
        QFile saved(recovery.filePath(backups.first()));
        QVERIFY(saved.open(QIODevice::ReadOnly));
        QCOMPARE(saved.readAll(), QByteArray("old"));
        QVERIFY(!QFileInfo::exists(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-removal.json"))));
    }

    void confirmedRemoteModificationPreservesOldCopy_data()
    {
        QTest::addColumn<QByteArray>("replyTag");
        QTest::newRow("reviewed version") << QByteArray("\"v2\"");
        QTest::newRow("different version") << QByteArray("\"v3\"");
    }

    void confirmedRemoteModificationPreservesOldCopy()
    {
        QFETCH(QByteArray, replyTag);
        QTemporaryDir root;
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v2"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.downloads.insert(url, QByteArray("new"));
        network.etags.insert(url, replyTag);
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("old"), qint64(3));
        local.close();
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("file.txt"), baseline);
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QString error;
        QVERIFY(SharedState::save(statePath, client.m_accountId, state, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        QCOMPARE(client.sharedSyncChanges().first().toMap().value(QStringLiteral("action")).toString(),
                 QStringLiteral("download"));
        client.confirmSharedSync();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        const bool succeeded = replyTag == "\"v2\"";
        QCOMPARE(applied.count(), succeeded ? 1 : 0);
        QVERIFY(local.open(QIODevice::ReadOnly));
        QCOMPARE(local.readAll(), succeeded ? QByteArray("new") : QByteArray("old"));
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &state, &error), SharedState::Loaded);
        QCOMPARE(state.files.value(QStringLiteral("file.txt")).etag,
                 succeeded ? QByteArray("\"v2\"") : QByteArray("\"v1\""));
        const int request = network.operations.lastIndexOf(QNetworkAccessManager::GetOperation);
        QVERIFY(request >= 0);
        QCOMPARE(network.matchConditions.at(request), QByteArray("\"v2\""));
        if (succeeded) {
            const QDir recovery(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-recovery")));
            const QStringList backups = recovery.entryList(QDir::Files | QDir::NoDotAndDotDot);
            QCOMPARE(backups.size(), 1);
            QFile old(recovery.filePath(backups.first()));
            QVERIFY(old.open(QIODevice::ReadOnly));
            QCOMPARE(old.readAll(), QByteArray("old"));
        }
    }

    void openingPlaceholderFetchesOnlySmallVerifiedNeighbors()
    {
        QTemporaryDir root;
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/selected.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"selected"</d:getetag><d:getcontentlength>6000000</d:getcontentlength></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/small.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"small"</d:getetag><d:getcontentlength>5</d:getcontentlength></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/large.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"large"</d:getetag><d:getcontentlength>5242881</d:getcontentlength></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/unknown.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"unknown"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        SharedState::State state;
        QString error;
        for (const QString &name : {QStringLiteral("selected"), QStringLiteral("small"),
                                    QStringLiteral("large"), QStringLiteral("unknown")}) {
            const QString path = name + QStringLiteral(".txt");
            SyncPlanner::Baseline baseline;
            baseline.etag = QByteArray("\"") + name.toUtf8() + '"';
            QVERIFY2(SharedSnapshot::createPlaceholder(client.m_sharedRoot, client.m_accountId,
                                                        path, client.m_cacheRoot, &baseline.hash, &error), qPrintable(error));
            state.files.insert(path, baseline);
            const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/") + path;
            network.etags.insert(url, baseline.etag);
            network.downloads.insert(url, name.toUtf8());
        }
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error));
        QDesktopServices::setUrlHandler(QStringLiteral("file"), this, "open");
        client.requestOpenUri(QUrl::fromLocalFile(QDir(client.m_sharedRoot).filePath(
                                  QStringLiteral("selected.txt.aurooo"))));
        QTRY_COMPARE(opened.size(), 1);
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QCOMPARE(opened.first().toLocalFile(),
                 QDir(client.m_sharedRoot).filePath(QStringLiteral("selected.txt")));
        QVERIFY(QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("small.txt"))));
        QVERIFY(QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("large.txt.aurooo"))));
        QVERIFY(QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("unknown.txt.aurooo"))));
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        QCOMPARE(SharedState::load(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                   client.m_accountId, &state, &error), SharedState::Loaded);
        QVERIFY(state.files.value(QStringLiteral("selected.txt")).materialized);
        QVERIFY(state.files.value(QStringLiteral("small.txt")).materialized);
        QVERIFY(!state.files.value(QStringLiteral("large.txt")).materialized);
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    }

    void oversizedNeighborIsNotPublished()
    {
        QTemporaryDir root;
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/selected.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"selected"</d:getetag><d:getcontentlength>1</d:getcontentlength></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/neighbor.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"neighbor"</d:getetag><d:getcontentlength>1</d:getcontentlength></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        SharedState::State state;
        QString error;
        for (const QString &name : {QStringLiteral("selected"), QStringLiteral("neighbor")}) {
            const QString path = name + QStringLiteral(".txt");
            SyncPlanner::Baseline baseline;
            baseline.etag = QByteArray("\"") + name.toUtf8() + '"';
            QVERIFY(SharedSnapshot::createPlaceholder(client.m_sharedRoot, client.m_accountId,
                                                       path, client.m_cacheRoot, &baseline.hash, &error));
            state.files.insert(path, baseline);
            const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/") + path;
            network.etags.insert(url, baseline.etag);
            network.downloads.insert(url, name == QStringLiteral("neighbor")
                                     ? QByteArray(5 * 1024 * 1024 + 1, 'x') : QByteArray("x"));
        }
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error));
        QDesktopServices::setUrlHandler(QStringLiteral("file"), this, "open");
        client.requestOpenUri(QUrl::fromLocalFile(QDir(client.m_sharedRoot).filePath(
                                  QStringLiteral("selected.txt.aurooo"))));
        QTRY_COMPARE(opened.size(), 1);
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QVERIFY(!client.errorMessage().isEmpty());
        QVERIFY(QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("neighbor.txt.aurooo"))));
        QVERIFY(!QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("neighbor.txt"))));
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    }

    void placeholderFromAnotherAccountIsRejectedBeforeNetworkAccess()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QByteArray hash;
        QString error;
        QVERIFY(SharedSnapshot::createPlaceholder(client.m_sharedRoot, QStringLiteral("other-account"),
                                                   QStringLiteral("file.txt"), client.m_cacheRoot, &hash, &error));
        const int requestCount = network.urls.size();
        client.requestOpenUri(QUrl::fromLocalFile(QDir(client.m_sharedRoot).filePath(
                                  QStringLiteral("file.txt.aurooo"))));
        QVERIFY(!client.errorMessage().isEmpty());
        QCOMPARE(network.urls.size(), requestCount);
        QVERIFY(QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt.aurooo"))));
    }

    void confirmedMissingOnBothSidesClearsOnlyStaleRecord()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("file.txt"), baseline);
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QString error;
        QVERIFY(SharedState::save(statePath, client.m_accountId, state, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        QCOMPARE(client.sharedSyncChanges().first().toMap().value(QStringLiteral("action")).toString(),
                 QStringLiteral("remove-missing-record"));
        client.confirmSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &state, &error), SharedState::Loaded);
        QVERIFY(!state.files.contains(QStringLiteral("file.txt")));
        QVERIFY(!network.customVerbs.contains("DELETE"));
    }

    void confirmedDeletionConflictPreservesChangedCopy_data()
    {
        QTest::addColumn<bool>("remoteChanged");
        QTest::newRow("remote changed") << true;
        QTest::newRow("local changed") << false;
    }

    void confirmedDeletionConflictPreservesChangedCopy()
    {
        QFETCH(bool, remoteChanged);
        QTemporaryDir root;
        MockNetwork network;
        if (remoteChanged) {
            network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
            network.listingBody.replace("</d:multistatus>",
                R"(<d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v2"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)");
        } else {
            network.etags.insert(QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt"), "\"v2\"");
        }
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        if (!remoteChanged) {
            QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt")));
            QVERIFY(local.open(QIODevice::WriteOnly));
            QCOMPARE(local.write("new"), qint64(3));
        }
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("file.txt"), baseline);
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QString error;
        QVERIFY(SharedState::save(statePath, client.m_accountId, state, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        QCOMPARE(client.sharedSyncChanges().first().toMap().value(QStringLiteral("action")).toString(),
                 remoteChanged ? QStringLiteral("restore-remote-conflict")
                               : QStringLiteral("restore-local-conflict"));
        client.confirmSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &state, &error), SharedState::Loaded);
        QCOMPARE(state.files.value(QStringLiteral("file.txt")).etag, QByteArray("\"v2\""));
        if (remoteChanged) {
            QVERIFY(QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt.aurooo"))));
        } else {
            const int request = network.operations.lastIndexOf(QNetworkAccessManager::PutOperation);
            QVERIFY(request >= 0);
            QCOMPARE(network.conditions.at(request), QByteArray("*"));
            QCOMPARE(network.uploadedBody, QByteArray("new"));
        }
    }

    void confirmedSimultaneousEditsKeepBothVersions_data()
    {
        QTest::addColumn<bool>("hadBaseline");
        QTest::addColumn<bool>("materializedBase");
        QTest::newRow("both changed") << true << true;
        QTest::newRow("independently created") << false << true;
        QTest::newRow("placeholder replaced by local file") << true << false;
    }

    void confirmedSimultaneousEditsKeepBothVersions()
    {
        QFETCH(bool, hadBaseline);
        QFETCH(bool, materializedBase);
        QTemporaryDir root;
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v2"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.downloads.insert(url, QByteArray("server"));
        network.etags.insert(url, QByteArray("\"v2\""));
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("local"), qint64(5));
        local.close();
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = materializedBase;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        if (hadBaseline)
            state.files.insert(QStringLiteral("file.txt"), baseline);
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QString error;
        QVERIFY(SharedState::save(statePath, client.m_accountId, state, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        QCOMPARE(client.sharedSyncChanges().first().toMap().value(QStringLiteral("action")).toString(),
                 QStringLiteral("preserve-both-conflict"));
        client.confirmSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        QVERIFY(local.open(QIODevice::ReadOnly));
        QCOMPARE(local.readAll(), QByteArray("server"));
        const QByteArray hash = QCryptographicHash::hash("local", QCryptographicHash::Sha256).toHex();
        const QString copyPath = QStringLiteral("file.txt.conflict-")
            + QString::fromLatin1(hash.left(12)) + QStringLiteral(".txt");
        QFile copy(QDir(client.m_sharedRoot).filePath(copyPath));
        QVERIFY(copy.open(QIODevice::ReadOnly));
        QCOMPARE(copy.readAll(), QByteArray("local"));
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &state, &error), SharedState::Loaded);
        QCOMPARE(state.files.value(QStringLiteral("file.txt")).etag, QByteArray("\"v2\""));
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 2);
        QCOMPARE(client.sharedSyncChanges().size(), 1);
        QCOMPARE(client.sharedSyncChanges().first().toMap().value(QStringLiteral("path")).toString(),
                 copyPath);
        QCOMPARE(client.sharedSyncChanges().first().toMap().value(QStringLiteral("action")).toString(),
                 QStringLiteral("upload"));
    }

    void conflictCopyCollisionNeverOverwritesUserFile()
    {
        QTemporaryDir root;
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v2"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.downloads.insert(url, QByteArray("server"));
        network.etags.insert(url, QByteArray("\"v2\""));
        network.heldPaths.insert(url);
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("local"), qint64(5));
        local.close();
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("file.txt"), baseline);
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        client.confirmSharedSync();
        QTRY_VERIFY(network.heldReplies.contains(url));
        const QByteArray hash = QCryptographicHash::hash("local", QCryptographicHash::Sha256).toHex();
        QFile collision(QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt.conflict-")
                        + QString::fromLatin1(hash.left(12)) + QStringLiteral(".txt")));
        QVERIFY(collision.open(QIODevice::WriteOnly));
        QCOMPARE(collision.write("mine"), qint64(4));
        collision.close();
        network.heldReplies.value(url)->complete();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QVERIFY(!client.errorMessage().isEmpty());
        QVERIFY(local.open(QIODevice::ReadOnly));
        QCOMPARE(local.readAll(), QByteArray("local"));
        QVERIFY(collision.open(QIODevice::ReadOnly));
        QCOMPARE(collision.readAll(), QByteArray("mine"));
    }

    void confirmedMissingRemotePlaceholderIsPreserved()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        SyncPlanner::Baseline baseline;
        baseline.etag = "\"v1\"";
        QString error;
        QVERIFY2(SharedSnapshot::createPlaceholder(client.m_sharedRoot, client.m_accountId,
                    QStringLiteral("file.txt"), client.m_cacheRoot, &baseline.hash, &error), qPrintable(error));
        SharedState::State state;
        state.files.insert(QStringLiteral("file.txt"), baseline);
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QVERIFY(SharedState::save(statePath, client.m_accountId, state, &error));
        const QString placeholder = QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt.aurooo"));
        QFile before(placeholder);
        QVERIFY(before.open(QIODevice::ReadOnly));
        const QByteArray original = before.readAll();
        before.close();
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        client.confirmSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        QVERIFY(!QFileInfo::exists(placeholder));
        const QDir recovery(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-recovery")));
        const QStringList backups = recovery.entryList(QDir::Files | QDir::NoDotAndDotDot);
        QCOMPARE(backups.size(), 1);
        QFile saved(recovery.filePath(backups.first()));
        QVERIFY(saved.open(QIODevice::ReadOnly));
        QCOMPARE(saved.readAll(), original);
    }

    void confirmedRemoteFolderDeletionRemovesOnlyEmptyLocalFolders()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(QDir(client.m_sharedRoot).filePath(QStringLiteral("a/b"))));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("a/b/file.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("old"), qint64(3));
        local.close();
        SharedState::State state;
        state.directories.insert(QStringLiteral("a"));
        state.directories.insert(QStringLiteral("a/b"));
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("a/b/file.txt"), baseline);
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QString error;
        QVERIFY(SharedState::save(statePath, client.m_accountId, state, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        client.confirmSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        QVERIFY(!QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("a"))));
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &state, &error), SharedState::Loaded);
        QVERIFY(state.files.isEmpty());
        QVERIFY(state.directories.isEmpty());
    }

    void confirmedLocalFolderDeletion_data()
    {
        QTest::addColumn<bool>("newChild");
        QTest::addColumn<int>("folderStatus");
        QTest::addColumn<bool>("strongEtag");
        QTest::newRow("reviewed files and empty folder") << false << 204 << true;
        QTest::newRow("new child after file deletion") << true << 204 << true;
        QTest::newRow("folder changed before deletion") << false << 412 << true;
        QTest::newRow("folder without strong version") << false << 204 << false;
    }

    void confirmedLocalFolderDeletion()
    {
        QFETCH(bool, newChild);
        QFETCH(int, folderStatus);
        QFETCH(bool, strongEtag);
        QTemporaryDir root;
        MockNetwork network;
        const QString rootUrl = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        const QString folderUrl = rootUrl + QStringLiteral("folder/");
        const QString fileUrl = folderUrl + QStringLiteral("file.txt");
        network.listingBodies.insert(rootUrl,
            R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"folder-v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)");
        const QByteArray self = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"folder-v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>)";
        const QByteArray file = R"(<d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"file-v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>)";
        const QByteArray added = R"(<d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/new.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"new"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>)";
        network.listingBodies.insert(folderUrl, self + file + "</d:multistatus>");
        QByteArray after = self;
        after.replace("\"folder-v1\"", strongEtag ? "\"folder-v2\"" : "W/\"folder-v2\"");
        network.listingBodiesAfterDelete.insert(folderUrl,
            after + (newChild ? added : QByteArray()) + "</d:multistatus>");
        network.mutationStatuses.insert(folderUrl, folderStatus);

        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        SharedState::State state;
        state.directories.insert(QStringLiteral("folder"));
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"file-v1\"";
        baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("folder/file.txt"), baseline);
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QString error;
        QVERIFY(SharedState::save(statePath, client.m_accountId, state, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        QVERIFY(!network.customVerbs.contains("DELETE"));
        client.confirmSharedSync();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        const int fileDelete = network.urls.indexOf(QUrl(QStringLiteral("https://cloud.example.test") + fileUrl));
        QVERIFY(fileDelete >= 0);
        QCOMPARE(network.customVerbs.at(fileDelete), QByteArray("DELETE"));
        QCOMPARE(network.matchConditions.at(fileDelete), QByteArray("\"file-v1\""));
        int folderDelete = -1;
        for (int i = 0; i < network.urls.size(); ++i) {
            if (network.urls.at(i).path() == folderUrl && network.customVerbs.at(i) == "DELETE")
                folderDelete = i;
        }
        const bool succeeded = !newChild && folderStatus == 204;
        QCOMPARE(applied.count(), succeeded ? 1 : 0);
        QCOMPARE(folderDelete >= 0, !newChild);
        if (folderDelete >= 0) {
            QVERIFY(folderDelete > fileDelete);
            QCOMPARE(network.matchConditions.at(folderDelete),
                     strongEtag ? QByteArray("\"folder-v2\"") : QByteArray());
        }
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &state, &error), SharedState::Loaded);
        QVERIFY(!state.files.contains(QStringLiteral("folder/file.txt")));
        QCOMPARE(state.directories.contains(QStringLiteral("folder")), !succeeded);
        if (!succeeded)
            QVERIFY(!client.errorMessage().isEmpty());
    }

    void nestedServerFoldersAreDeletedFromLeaves()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString rootUrl = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        const QString parentUrl = rootUrl + QStringLiteral("a/");
        const QString childUrl = parentUrl + QStringLiteral("b/");
        const QByteArray start = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>)";
        const QByteArray end = R"(</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        network.listingBodies.insert(childUrl, start + childUrl.toUtf8() + end);
        network.listingBodiesAfterDelete.insert(parentUrl, start + parentUrl.toUtf8() + end);
        client.m_sharedBase.directories.insert(QStringLiteral("a"));
        client.m_sharedBase.directories.insert(QStringLiteral("a/b"));
        QString error;
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QVERIFY(SharedState::save(statePath, client.m_accountId, client.m_sharedBase, &error));
        client.m_sharedRemoteDirectoryDeleteQueue.enqueue(
            SyncPlanner::Change{QStringLiteral("a/b"), SyncPlanner::DeleteRemoteDirectory, "\"v1\"", {}});
        client.m_sharedRemoteDirectoryDeleteQueue.enqueue(
            SyncPlanner::Change{QStringLiteral("a"), SyncPlanner::DeleteRemoteDirectory, "\"v1\"", {}});
        client.m_sharedApplyPending = true;
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.applyNextSharedRemoteDirectoryDelete();
        QTRY_COMPARE(applied.count(), 1);
        QStringList deleted;
        for (int i = 0; i < network.urls.size(); ++i) {
            if (network.customVerbs.at(i) == "DELETE")
                deleted.append(network.urls.at(i).path());
        }
        QCOMPARE(deleted, QStringList({childUrl, parentUrl}));
        SharedState::State state;
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &state, &error), SharedState::Loaded);
        QVERIFY(state.directories.isEmpty());
    }

    void recreatedFilePreventsLocalFolderDeletion()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(QDir(client.m_sharedRoot).filePath(QStringLiteral("folder"))));
        SharedState::State state;
        state.directories.insert(QStringLiteral("folder"));
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        network.heldPaths.insert(url);
        client.confirmSharedSync();
        QVERIFY(network.heldReplies.contains(url));
        QFile created(QDir(client.m_sharedRoot).filePath(QStringLiteral("folder/new.txt")));
        QVERIFY(created.open(QIODevice::WriteOnly));
        QCOMPARE(created.write("new"), qint64(3));
        created.close();
        network.heldReplies.value(url)->complete();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QVERIFY(!client.errorMessage().isEmpty());
        QVERIFY(created.open(QIODevice::ReadOnly));
        QCOMPARE(created.readAll(), QByteArray("new"));
    }

    void interruptedSharedRemovalRecoversWithoutDiscardingData_data()
    {
        QTest::addColumn<bool>("moved");
        QTest::addColumn<bool>("committed");
        QTest::newRow("before move") << false << false;
        QTest::newRow("after move") << true << false;
        QTest::newRow("after state update") << true << true;
    }

    void interruptedSharedRemovalRecoversWithoutDiscardingData()
    {
        QFETCH(bool, moved);
        QFETCH(bool, committed);
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        const QString recovery = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-recovery"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QVERIFY(QDir().mkpath(recovery));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("old"), qint64(3));
        local.close();
        SharedState::PendingRemoval pending;
        pending.path = QStringLiteral("file.txt");
        pending.backupName = QStringLiteral("saved");
        pending.baseline.materialized = true;
        pending.baseline.etag = "\"v1\"";
        pending.baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        client.m_sharedBase.files.insert(pending.path, pending.baseline);
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        const QString journal = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-removal.json"));
        QString error;
        QVERIFY2(SharedState::save(statePath, client.m_accountId, client.m_sharedBase, &error), qPrintable(error));
        QVERIFY2(SharedState::savePendingRemoval(journal, client.m_accountId, pending, &error), qPrintable(error));
        if (moved) {
            QVERIFY2(SharedSnapshot::quarantineFile(client.m_sharedRoot, pending.path,
                        pending.baseline.hash, recovery, pending.backupName, &error), qPrintable(error));
        }
        if (committed) {
            client.m_sharedBase.files.remove(pending.path);
            QVERIFY2(SharedState::save(statePath, client.m_accountId, client.m_sharedBase, &error),
                     qPrintable(error));
        }
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        QVERIFY(!QFileInfo::exists(journal));
        QCOMPARE(local.exists(), !moved);
        QCOMPARE(QFileInfo::exists(QDir(recovery).filePath(pending.backupName)), moved);
        SharedState::State state;
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &state, &error), SharedState::Loaded);
        QCOMPARE(state.files.contains(pending.path), !moved);
    }

    void interruptedSharedRemovalPreservesRecreatedFile()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        const QString recovery = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-recovery"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QVERIFY(QDir().mkpath(recovery));
        SharedState::PendingRemoval pending;
        pending.path = QStringLiteral("file.txt");
        pending.backupName = QStringLiteral("saved");
        pending.baseline.materialized = true;
        pending.baseline.etag = "\"v1\"";
        pending.baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        client.m_sharedBase.files.insert(pending.path, pending.baseline);
        const QString journal = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-removal.json"));
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QString error;
        QVERIFY(SharedState::save(statePath, client.m_accountId, client.m_sharedBase, &error));
        QVERIFY(SharedState::savePendingRemoval(journal, client.m_accountId, pending, &error));
        QFile backup(QDir(recovery).filePath(pending.backupName));
        QVERIFY(backup.open(QIODevice::WriteOnly));
        QCOMPARE(backup.write("old"), qint64(3));
        backup.close();
        QFile recreated(QDir(client.m_sharedRoot).filePath(pending.path));
        QVERIFY(recreated.open(QIODevice::WriteOnly));
        QCOMPARE(recreated.write("new"), qint64(3));
        recreated.close();
        client.previewSharedSync();
        QVERIFY(!client.m_sharedScanBusy);
        QVERIFY(!client.errorMessage().isEmpty());
        QVERIFY(QFileInfo::exists(journal));
        QVERIFY(recreated.open(QIODevice::ReadOnly));
        QCOMPARE(recreated.readAll(), QByteArray("new"));
        QVERIFY(backup.open(QIODevice::ReadOnly));
        QCOMPARE(backup.readAll(), QByteArray("old"));
    }

    void interruptedDownloadRecovers_data()
    {
        QTest::addColumn<int>("step");
        QTest::addColumn<bool>("conflict");
        QTest::addColumn<bool>("hadBaseline");
        QTest::addColumn<bool>("materializedBase");
        QTest::newRow("before move") << 0 << false << true << true;
        QTest::newRow("after move") << 1 << false << true << true;
        QTest::newRow("after publication") << 2 << false << true << true;
        QTest::newRow("after state update") << 3 << false << true << true;
        QTest::newRow("changed local copy after move") << 1 << true << true << true;
        QTest::newRow("independent copies before move") << 0 << true << false << true;
        QTest::newRow("independent copies after move") << 1 << true << false << true;
        QTest::newRow("independent copies after publication") << 2 << true << false << true;
        QTest::newRow("independent copies after state update") << 3 << true << false << true;
        QTest::newRow("replaced placeholder before move") << 0 << true << true << false;
        QTest::newRow("replaced placeholder after move") << 1 << true << true << false;
        QTest::newRow("replaced placeholder after publication") << 2 << true << true << false;
        QTest::newRow("replaced placeholder after state update") << 3 << true << true << false;
    }

    void interruptedDownloadRecovers()
    {
        QFETCH(int, step);
        QFETCH(bool, conflict);
        QFETCH(bool, hadBaseline);
        QFETCH(bool, materializedBase);
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        const QString recovery = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-recovery"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QVERIFY(QDir().mkpath(recovery));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("old"), qint64(3));
        local.close();
        QFile staged(QDir(recovery).filePath(QStringLiteral("staged")));
        QVERIFY(staged.open(QIODevice::WriteOnly));
        QCOMPARE(staged.write("new"), qint64(3));
        staged.close();
        SharedState::PendingRemoval pending;
        pending.path = QStringLiteral("file.txt");
        pending.backupName = QStringLiteral("backup");
        pending.baseline.materialized = materializedBase;
        pending.baseline.etag = "\"v1\"";
        pending.baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        if (conflict) {
            pending.sourceHash = pending.baseline.hash;
            pending.baseline.hash = QCryptographicHash::hash("base", QCryptographicHash::Sha256).toHex();
        }
        pending.stagedName = QStringLiteral("staged");
        pending.newEtag = "\"v2\"";
        pending.newHash = QCryptographicHash::hash("new", QCryptographicHash::Sha256).toHex();
        pending.hadBaseline = hadBaseline;
        SharedState::State state;
        if (hadBaseline)
            state.files.insert(pending.path, pending.baseline);
        const QString journal = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-removal.json"));
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QString error;
        QVERIFY(SharedState::save(statePath, client.m_accountId, state, &error));
        QVERIFY(SharedState::savePendingRemoval(journal, client.m_accountId, pending, &error));
        if (step >= 1)
            QVERIFY2(SharedSnapshot::quarantineFile(client.m_sharedRoot, pending.path,
                        conflict ? pending.sourceHash : pending.baseline.hash,
                        recovery, pending.backupName, &error), qPrintable(error));
        if (step >= 2) {
            QVERIFY2(SharedSnapshot::linkVerifiedFile(recovery, pending.stagedName,
                        client.m_sharedRoot, pending.path, pending.newHash, &error), qPrintable(error));
        }
        if (step >= 3) {
            SyncPlanner::Baseline replacement;
            replacement.materialized = true;
            replacement.etag = pending.newEtag;
            replacement.hash = pending.newHash;
            state.files.insert(pending.path, replacement);
            QVERIFY(SharedState::save(statePath, client.m_accountId, state, &error));
        }
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        QVERIFY(!QFileInfo::exists(journal));
        QVERIFY(local.open(QIODevice::ReadOnly));
        QCOMPARE(local.readAll(), step == 0 ? QByteArray("old") : QByteArray("new"));
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &state, &error), SharedState::Loaded);
        if (step == 0 && !hadBaseline)
            QVERIFY(!state.files.contains(pending.path));
        else
            QCOMPARE(state.files.value(pending.path).etag,
                     step == 0 ? pending.baseline.etag : pending.newEtag);
    }

    void interruptedDownloadDoesNotOverwriteNewLocalChanges()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        const QString recovery = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-recovery"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QVERIFY(QDir().mkpath(recovery));
        SharedState::PendingRemoval pending;
        pending.path = QStringLiteral("file.txt");
        pending.backupName = QStringLiteral("backup");
        pending.stagedName = QStringLiteral("staged");
        pending.baseline.materialized = true;
        pending.baseline.etag = "\"v1\"";
        pending.baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        pending.newEtag = "\"v2\"";
        pending.newHash = QCryptographicHash::hash("new", QCryptographicHash::Sha256).toHex();
        SharedState::State state;
        state.files.insert(pending.path, pending.baseline);
        QString error;
        const QString journal = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-removal.json"));
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error));
        QVERIFY(SharedState::savePendingRemoval(journal, client.m_accountId, pending, &error));
        for (const auto &entry : {qMakePair(QDir(recovery).filePath(QStringLiteral("backup")), QByteArray("old")),
                                  qMakePair(QDir(recovery).filePath(QStringLiteral("staged")), QByteArray("new")),
                                  qMakePair(QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt")), QByteArray("edited"))}) {
            QFile file(entry.first);
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write(entry.second), qint64(entry.second.size()));
        }

        client.previewSharedSync();
        QVERIFY(!client.m_sharedScanBusy);
        QVERIFY(!client.errorMessage().isEmpty());
        QVERIFY(QFileInfo::exists(journal));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt")));
        QVERIFY(local.open(QIODevice::ReadOnly));
        QCOMPARE(local.readAll(), QByteArray("edited"));
        QFile backup(QDir(recovery).filePath(QStringLiteral("backup")));
        QVERIFY(backup.open(QIODevice::ReadOnly));
        QCOMPARE(backup.readAll(), QByteArray("old"));
    }

    void interruptedConflictRejectsInvalidStaging_data()
    {
        QTest::addColumn<bool>("missing");
        QTest::newRow("missing staging file") << true;
        QTest::newRow("changed staging file") << false;
    }

    void interruptedConflictRejectsInvalidStaging()
    {
        QFETCH(bool, missing);
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        const QString recovery = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-recovery"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QVERIFY(QDir().mkpath(recovery));
        SharedState::PendingRemoval pending;
        pending.path = QStringLiteral("file.txt");
        pending.backupName = QStringLiteral("backup");
        pending.stagedName = QStringLiteral("staged");
        pending.baseline.materialized = false;
        pending.baseline.etag = "\"v1\"";
        pending.baseline.hash = QCryptographicHash::hash("placeholder", QCryptographicHash::Sha256).toHex();
        pending.sourceHash = QCryptographicHash::hash("local", QCryptographicHash::Sha256).toHex();
        pending.newEtag = "\"v2\"";
        pending.newHash = QCryptographicHash::hash("server", QCryptographicHash::Sha256).toHex();
        client.m_sharedBase.files.insert(pending.path, pending.baseline);
        QFile backup(QDir(recovery).filePath(pending.backupName));
        QVERIFY(backup.open(QIODevice::WriteOnly));
        QCOMPARE(backup.write("local"), qint64(5));
        backup.close();
        if (!missing) {
            QFile staged(QDir(recovery).filePath(pending.stagedName));
            QVERIFY(staged.open(QIODevice::WriteOnly));
            QCOMPARE(staged.write("other"), qint64(5));
        }
        const QString journal = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-removal.json"));
        QString error;
        QVERIFY(SharedState::savePendingRemoval(journal, client.m_accountId, pending, &error));
        QVERIFY(!client.recoverSharedRemoval(&error));
        QVERIFY(!error.isEmpty());
        QVERIFY(QFileInfo::exists(journal));
        QVERIFY(!QFileInfo::exists(QDir(client.m_sharedRoot).filePath(pending.path)));
        QVERIFY(backup.open(QIODevice::ReadOnly));
        QCOMPARE(backup.readAll(), QByteArray("local"));
        QCOMPARE(client.m_sharedBase.files.value(pending.path).etag, pending.baseline.etag);
    }

    void confirmedMissingLocalFileDeletesOnlyReviewedRemoteVersion()
    {
        QFETCH(int, status);
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        network.mutationStatus = status;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("file.txt"), baseline);
        QString error;
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QVERIFY(SharedState::save(statePath, client.m_accountId, state, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        QCOMPARE(client.sharedSyncChanges().first().toMap().value(QStringLiteral("action")).toString(),
                 QStringLiteral("delete-remote"));
        client.confirmSharedSync();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QCOMPARE(applied.count(), status == 204 ? 1 : 0);
        const int request = network.customVerbs.lastIndexOf("DELETE");
        QVERIFY(request >= 0);
        QCOMPARE(network.matchConditions.at(request), QByteArray("\"v1\""));
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &state, &error), SharedState::Loaded);
        QCOMPARE(state.files.contains(QStringLiteral("file.txt")), status != 204);
        if (status != 204)
            QVERIFY(client.errorMessage().contains(QStringLiteral("412")));
    }

    void restoredLocalFilePreventsPendingRemoteDeletion()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("file.txt"), baseline);
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        const QString rootPath = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        network.heldPaths.insert(rootPath);
        client.confirmSharedSync();
        QVERIFY(network.heldReplies.contains(rootPath));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("restored"), qint64(8));
        local.close();
        network.heldReplies.value(rootPath)->complete();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QVERIFY(!network.customVerbs.contains("DELETE"));
        QVERIFY(!client.errorMessage().isEmpty());
    }

    void boundedDownloadEnforcesLimitAndIfMatch()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        const QString path = QStringLiteral("/nextcloud/remote.php/dav/files/alice/small.txt");
        network.downloads.insert(path, QByteArray("12345"));
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));

        const QString target = QDir(root.path()).filePath(QStringLiteral("target"));
        bool completed = false;
        bool succeeded = false;
        QString error;
        client.downloadFile(QStringLiteral("small.txt"), QStringLiteral("small.txt"), target,
                            QByteArray(),
                            [&](bool ok, const QString &message, bool, const QByteArray &, bool) {
            succeeded = ok;
            error = message;
            completed = true;
        }, QByteArray("\"expected\""), 4);
        QTRY_VERIFY(completed);
        QVERIFY(!succeeded);
        QVERIFY(!error.isEmpty());
        QVERIFY(!QFileInfo::exists(target));
        QCOMPARE(network.matchConditions.last(), QByteArray("\"expected\""));

        completed = false;
        client.downloadFile(QStringLiteral("small.txt"), QStringLiteral("small.txt"), target,
                            QByteArray(),
                            [&](bool ok, const QString &, bool, const QByteArray &, bool) {
            succeeded = ok;
            completed = true;
        }, QByteArray("\"expected\""), 5);
        QTRY_VERIFY(completed);
        QVERIFY(succeeded);
        QFile downloaded(target);
        QVERIFY(downloaded.open(QIODevice::ReadOnly));
        QCOMPARE(downloaded.readAll(), QByteArray("12345"));
    }

    void backgroundSharedScanOnlyDetectsChanges()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/new.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        client.m_isBackgroundSync = true;
        QSignalSpy finished(&client, &NextcloudClient::syncFinished);
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        client.previewSharedSync();
        QTRY_COMPARE(finished.count(), 1);
        QCOMPARE(finished.first().first().toBool(), true);
        QCOMPARE(review.count(), 0);
        QVERIFY(!QFileInfo::exists(client.m_sharedRoot));
        QSettings settings;
        settings.sync();
        QCOMPARE(settings.value(client.accountSetting(
                     QStringLiteral("shared/detectedChanges"))).toInt(), 1);
        QVERIFY(settings.contains(client.accountSetting(QStringLiteral("shared/lastChecked"))));
        client.m_isBackgroundSync = false;
        client.readBackgroundSharedStatus();
        QVERIFY(client.syncStatus().contains(QStringLiteral("1")));
    }

    void failedBackgroundSharedScanPreservesEarlierDetection()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        network.status = 0;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QSettings settings;
        settings.setValue(client.accountSetting(QStringLiteral("shared/detectedChanges")), 2);
        settings.sync();
        client.m_isBackgroundSync = true;
        QSignalSpy finished(&client, &NextcloudClient::syncFinished);
        client.previewSharedSync();
        QTRY_COMPARE(finished.count(), 1);
        QCOMPARE(finished.first().first().toBool(), false);
        settings.sync();
        QCOMPARE(settings.value(client.accountSetting(
                     QStringLiteral("shared/detectedChanges"))).toInt(), 2);
        QVERIFY(!settings.value(client.accountSetting(
                     QStringLiteral("shared/checkError"))).toString().isEmpty());
        QVERIFY(!QFileInfo::exists(client.m_sharedRoot));
    }

    void sharedScanRejectsIncompleteListings()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/new.txt</d:href><d:propstat><d:prop><d:resourcetype/></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        client.previewSharedSync();
        QTRY_VERIFY(!client.sharedScanBusy());
        QVERIFY(!client.errorMessage().isEmpty());
        QVERIFY(client.sharedSyncChanges().isEmpty());
        QCOMPARE(review.count(), 0);
    }

    void sharedScanDistinguishesUnknownAndEmptyFileSizes()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/empty</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"1"</d:getetag><d:getcontentlength>0</d:getcontentlength></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/unknown</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"2"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        network.listingBody.replace("</d:multistatus>",
            R"(<d:response><d:href>/nextcloud/remote.php/dav/files/alice/invalid</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"3"</d:getetag><d:getcontentlength>-1</d:getcontentlength></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)");
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        const SyncPlanner::Remote empty = client.m_sharedRemoteFiles.value(QStringLiteral("empty"));
        const SyncPlanner::Remote unknown = client.m_sharedRemoteFiles.value(QStringLiteral("unknown"));
        QVERIFY(empty.sizeKnown);
        QCOMPARE(empty.size, qulonglong(0));
        QVERIFY(!unknown.sizeKnown);
        QVERIFY(!client.m_sharedRemoteFiles.value(QStringLiteral("invalid")).sizeKnown);
    }

    void sharedScanRejectsMissingExistingRoot()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        SharedState::State state;
        SyncPlanner::Baseline item;
        item.etag = "\"v1\"";
        item.hash = QByteArray(64, 'a');
        state.files.insert(QStringLiteral("file.txt"), item);
        QString error;
        QVERIFY2(SharedState::save(QDir(client.m_cacheRoot).filePath(
                                     QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error), qPrintable(error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        client.previewSharedSync();
        QVERIFY(!client.sharedScanBusy());
        QVERIFY(!client.errorMessage().isEmpty());
        QVERIFY(client.sharedSyncChanges().isEmpty());
        QCOMPARE(review.count(), 0);
    }

    void sharedScanTraversesNestedDirectories()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        network.listingBodies.insert(QStringLiteral("/nextcloud/remote.php/dav/files/alice/"),
            R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"folder"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)");
        network.listingBodies.insert(QStringLiteral("/nextcloud/remote.php/dav/files/alice/folder/"),
            R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/new.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"file"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)");
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        QCOMPARE(client.sharedSyncChanges().size(), 2);
        QCOMPARE(client.sharedSyncChanges()[0].toMap().value(QStringLiteral("path")).toString(),
                 QStringLiteral("folder/new.txt"));
        QCOMPARE(client.sharedSyncChanges()[1].toMap().value(QStringLiteral("action")).toString(),
                 QStringLiteral("create-local-directory"));
        QVERIFY(!QFileInfo::exists(client.m_sharedRoot));
    }

    void browserRestartAndLogout()
    {
        QDesktopServices::setUrlHandler(QStringLiteral("https"), this, "open");
        MockNetwork network;
        QString tokenPath;
        {
            NextcloudClient client(nullptr, &network);
            tokenPath = client.tokenDirectory();
            client.browserLogin(QStringLiteral("https://cloud.example.test/nextcloud"));
            QTRY_VERIFY(client.authenticated());
            QVERIFY(client.persistentFeaturesAvailable());
            QVERIFY(TokenStore(tokenPath).exists());
            QVERIFY(QFileInfo(QDir(tokenPath).filePath("session.json")).permissions()
                    == (QFile::ReadOwner | QFile::WriteOwner | QFile::ReadUser | QFile::WriteUser));
            for (const QUrl &url : network.urls)
                QVERIFY(!url.toString().contains(QStringLiteral("dedicated-token")));
            QCOMPARE(network.authorizations.at(0), QByteArray());
            QCOMPARE(network.authorizations.at(1), QByteArray());
            QVERIFY(!network.authorizations.at(2).isEmpty());
        }
        {
            NextcloudClient client(nullptr, &network);
            client.resumeLogin();
            QTRY_VERIFY(client.authenticated());
            QVERIFY(client.persistentFeaturesAvailable());
            client.logout();
            QVERIFY(!client.authenticated());
            QVERIFY(!TokenStore(tokenPath).exists());
            QTRY_VERIFY(client.m_replies.isEmpty());
            QCOMPARE(network.urls.last().path(),
                     QStringLiteral("/nextcloud/ocs/v2.php/core/apppassword"));
            QCOMPARE(network.operations.last(), QNetworkAccessManager::DeleteOperation);
            QCOMPARE(network.authorizations.last(),
                     QByteArray("Basic ") + QByteArray("alice:dedicated-token").toBase64());
            QVERIFY(client.errorMessage().isEmpty());
        }
        {
            NextcloudClient client(nullptr, &network);
            client.resumeLogin();
            QVERIFY(!client.authenticated());
        }
        QDesktopServices::unsetUrlHandler(QStringLiteral("https"));
    }

    void expiredTokenKeepsCachedBrowsingAvailable()
    {
        MockNetwork network;
        {
            NextcloudClient client(nullptr, &network);
            client.m_davUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/");
            client.m_collectionUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/files/alice/");
            client.m_pendingUsername = QStringLiteral("alice");
            client.m_pendingPassword = QStringLiteral("dedicated-token");
            client.m_tokenLogin = true;
            QVERIFY(client.selectAccount());
            QVERIFY(client.saveCredentials());
            QSettings().setValue(client.accountSetting("offline/pins"),
                                 QVariantMap{{QStringLiteral("kept.txt"), false}});
            QVERIFY(client.saveDirectoryListing(QString(), {
                QVariantMap{{"path", "kept.txt"}, {"name", "kept.txt"},
                            {"isDirectory", false}, {"size", 4}}
            }));
        }
        network.status = 401;
        NextcloudClient client(nullptr, &network);
        QDesktopServices::setUrlHandler(QStringLiteral("file"), this, "open");
        client.resumeLogin();
        QTRY_VERIFY(!client.busy());
        QVERIFY(client.authenticated());
        QVERIFY(!client.onlineReady());
        QVERIFY(client.sessionNotice().contains(QStringLiteral("expired")));
        QCOMPARE(client.filesForPath(QString()).first().toMap().value("name").toString(),
                 QStringLiteral("kept.txt"));
        client.openFile(QStringLiteral("kept.txt"), QStringLiteral("kept.txt"));
        QCOMPARE(opened.size(), 0);
        const int requestCount = network.urls.size();
        client.deleteRemoteFile(QStringLiteral("kept.txt"), false);
        QCOMPARE(network.urls.size(), requestCount);
        QVERIFY(!client.errorMessage().isEmpty());
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    }

    void rejectsForeignPollEndpoint()
    {
        MockNetwork network;
        network.foreignPoll = true;
        NextcloudClient client(nullptr, &network);
        client.browserLogin(QStringLiteral("https://cloud.example.test/nextcloud"));
        QTRY_VERIFY(!client.busy());
        QVERIFY(!client.authenticated());
        QVERIFY(!client.errorMessage().isEmpty());
        QCOMPARE(network.urls.size(), 1);
        QVERIFY(!TokenStore(client.tokenDirectory()).exists());
    }

    void resumeOfflineUsesCachedAccount()
    {
        MockNetwork network;
        {
            NextcloudClient client(nullptr, &network);
            client.m_davUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/");
            client.m_collectionUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/files/alice/");
            client.m_pendingUsername = QStringLiteral("alice");
            client.m_pendingPassword = QStringLiteral("dedicated-token");
            client.m_tokenLogin = true;
            QVERIFY(client.saveCredentials());
        }
        network.status = 0;
        NextcloudClient client(nullptr, &network);
        client.resumeLogin();
        QTRY_VERIFY(!client.busy());
        QVERIFY(client.authenticated());
        QVERIFY(!client.onlineReady());
        QVERIFY(client.sessionNotice().contains(QStringLiteral("Showing saved folders")));
        QVERIFY(client.persistentFeaturesAvailable());
    }

    void cachedTreeOpensBeforeLoginAndRefreshesAfterRetry()
    {
        MockNetwork network;
        const QString principal = QStringLiteral("/nextcloud/remote.php/dav/");
        {
            NextcloudClient client(nullptr, &network);
            client.m_davUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/");
            client.m_collectionUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/files/alice/");
            client.m_pendingUsername = QStringLiteral("alice");
            client.m_pendingPassword = QStringLiteral("dedicated-token");
            client.m_tokenLogin = true;
            QVERIFY(client.selectAccount());
            QVERIFY(client.saveCredentials());
            QSettings().setValue(client.accountSetting("offline/pins"),
                                 QVariantMap{{QStringLiteral("folder"), true}});
            QVERIFY(client.saveDirectoryListing(QString(), {
                QVariantMap{{"path", "folder"}, {"name", "folder"}, {"isDirectory", true}}
            }));
            QVERIFY(client.saveDirectoryListing(QStringLiteral("folder"), {
                QVariantMap{{"path", "folder/offline.txt"}, {"name", "offline.txt"},
                            {"isDirectory", false}, {"size", 7}}
            }));
        }
        network.heldPaths.insert(principal);
        NextcloudClient client(nullptr, &network);
        QDesktopServices::setUrlHandler(QStringLiteral("file"), this, "open");
        client.resumeLogin();
        QVERIFY(client.busy());
        QVERIFY(client.authenticated());
        QVERIFY(!client.onlineReady());
        QCOMPARE(client.filesForPath(QString()).first().toMap().value("name").toString(),
                 QStringLiteral("folder"));
        QCOMPARE(client.filesForPath(QStringLiteral("folder")).first().toMap().value("name").toString(),
                 QStringLiteral("offline.txt"));
        const int requestCount = network.urls.size();
        client.loadDirectory(QStringLiteral("folder"));
        client.openFile(QStringLiteral("folder/offline.txt"), QStringLiteral("offline.txt"));
        QCOMPARE(opened.size(), 0);
        client.openFile(QStringLiteral("missing.txt"), QStringLiteral("missing.txt"));
        QVERIFY(!client.errorMessage().isEmpty());
        QCOMPARE(network.urls.size(), requestCount);
        QVERIFY(network.heldReplies.contains(principal));
        network.status = 0;
        network.heldReplies.value(principal)->abort();
        QTRY_VERIFY(!client.busy());
        QVERIFY(client.authenticated());
        QVERIFY(!client.sessionNotice().isEmpty());
        QVERIFY(!client.onlineReady());
        QCOMPARE(client.filesForPath(QStringLiteral("folder")).size(), 1);
        network.heldPaths.clear();
        network.status = 200;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/new.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getcontentlength>3</d:getcontentlength></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        QSignalSpy refresh(&client, SIGNAL(listingRefreshRequested()));
        QVERIFY(client.m_reconnectTimer.isActive());
        QVERIFY(QMetaObject::invokeMethod(&client.m_reconnectTimer, "timeout"));
        QTRY_VERIFY(!client.busy());
        QVERIFY(client.onlineReady());
        QVERIFY(client.sessionNotice().isEmpty());
        QCOMPARE(client.filesForPath(QString()).first().toMap().value("name").toString(),
                 QStringLiteral("new.txt"));
        QCOMPARE(refresh.count(), 1);
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    }

    void changedPrincipalDoesNotReplaceCachedAccount()
    {
        MockNetwork network;
        {
            NextcloudClient client(nullptr, &network);
            client.m_davUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/");
            client.m_collectionUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/files/alice/");
            client.m_pendingUsername = QStringLiteral("alice");
            client.m_pendingPassword = QStringLiteral("dedicated-token");
            client.m_tokenLogin = true;
            QVERIFY(client.selectAccount());
            QVERIFY(client.saveCredentials());
            QVERIFY(client.saveDirectoryListing(QString(), {
                QVariantMap{{"path", "alice-only"}, {"name", "alice-only"}, {"isDirectory", true}}
            }));
        }
        network.principalUserId = QStringLiteral("bob");
        NextcloudClient client(nullptr, &network);
        client.resumeLogin();
        QTRY_VERIFY(!client.busy());
        QVERIFY(client.authenticated());
        QVERIFY(!client.onlineReady());
        QVERIFY(client.sessionNotice().contains(QStringLiteral("no longer matches")));
        QCOMPARE(client.filesForPath(QString()).first().toMap().value("name").toString(),
                 QStringLiteral("alice-only"));
        QCOMPARE(network.urls.size(), 1);
    }

    void logoutCancelsPendingRestore()
    {
        MockNetwork network;
        {
            NextcloudClient client(nullptr, &network);
            client.m_davUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/");
            client.m_collectionUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/files/alice/");
            client.m_pendingUsername = QStringLiteral("alice");
            client.m_pendingPassword = QStringLiteral("dedicated-token");
            client.m_tokenLogin = true;
            QVERIFY(client.saveCredentials());
        }
        network.heldPaths.insert(QStringLiteral("/nextcloud/remote.php/dav/"));
        NextcloudClient client(nullptr, &network);
        client.resumeLogin();
        QVERIFY(client.authenticated());
        QVERIFY(client.busy());
        client.logout();
        QVERIFY(!client.authenticated());
        QVERIFY(!client.busy());
        QVERIFY(client.filesForPath(QString()).isEmpty());
        QVERIFY(client.sessionNotice().isEmpty());
        QTRY_VERIFY(client.m_replies.isEmpty());
        QVERIFY(!client.authenticated());
    }

    void backgroundUsesSavedToken()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        client.m_davUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/");
        client.m_collectionUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/files/alice/");
        client.m_pendingUsername = QStringLiteral("alice");
        client.m_pendingPassword = QStringLiteral("dedicated-token");
        client.m_tokenLogin = true;
        QVERIFY(client.selectAccount());
        QSettings().setValue(client.accountSetting("offline/pins"),
                             QVariantMap{{QStringLiteral("alice.txt"), false}});
        QVERIFY(client.hasOfflinePins());
        QVERIFY(client.saveCredentials());
        QSignalSpy completed(&client, SIGNAL(syncFinished(bool)));
        client.runBackgroundSync();
        QTRY_COMPARE(completed.count(), 1);
        QVERIFY(completed.takeFirst().at(0).toBool());
        QVERIFY(!network.authorizations.isEmpty());
        QVERIFY(!network.authorizations.first().isEmpty());
    }

    void backgroundWithoutPinsStillChecksSharedFolder()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        client.m_davUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/");
        client.m_collectionUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/files/alice/");
        client.m_pendingUsername = QStringLiteral("alice");
        client.m_pendingPassword = QStringLiteral("dedicated-token");
        client.m_tokenLogin = true;
        QVERIFY(client.selectAccount());
        QVERIFY(client.saveCredentials());
        QSignalSpy completed(&client, SIGNAL(syncFinished(bool)));
        client.runBackgroundSync();
        QTRY_COMPARE(completed.count(), 1);
        QVERIFY(completed.first().first().toBool());
        QVERIFY(!network.urls.isEmpty());
        QVERIFY(!QFileInfo::exists(client.m_sharedRoot));
        QVERIFY(!client.syncing());
    }

    void accountCacheIsIsolated()
    {
        NextcloudClient client;
        client.m_collectionUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/files/alice/");
        QVERIFY(client.selectAccount());
        QVERIFY(client.saveDirectoryListing(QStringLiteral("private"),
                                           QVariantList{QVariantMap{{QStringLiteral("name"), QStringLiteral("alice.txt")}}}));
        const QString aliceDir = client.m_cacheRoot;
        QSettings().setValue(client.accountSetting("offline/pins"),
                             QVariantMap{{QStringLiteral("alice.txt"), false}});
        client.m_collectionUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/files/bob/");
        QVERIFY(client.selectAccount());
        QVERIFY(client.m_cacheRoot != aliceDir);
        QVERIFY(client.filesForPath(QStringLiteral("private")).isEmpty());
        QVERIFY(client.pinMap().isEmpty());
        QVERIFY(!client.hasOfflinePins());
        client.m_collectionUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/files/alice/");
        QVERIFY(client.selectAccount());
        QVERIFY(client.pinMap().contains(QStringLiteral("alice.txt")));
        QCOMPARE(client.filesForPath(QStringLiteral("private")).size(), 1);
    }

    void storageRejectsUnsafePermissionsAndRemovalFailure()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        TokenStore store(QDir(directory.path()).filePath(QStringLiteral("store")));
        QString error;
        QVERIFY(store.save(QJsonObject{{QStringLiteral("password"), QStringLiteral("secret")}}, &error));
        const QString path = QDir(directory.path()).filePath(QStringLiteral("store/session.json"));
        QVERIFY(QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner | QFile::ReadOther));
        QJsonObject data;
        QVERIFY(!store.load(&data, &error));
        QVERIFY(store.remove(&error));
        QVERIFY(QDir().mkdir(path));
        QVERIFY(!store.remove(&error));
        QVERIFY(error.contains(QStringLiteral("not completed")));
    }

    void failedRemovalKeepsSessionSignedIn()
    {
        NextcloudClient client;
        QVERIFY(QDir().mkpath(client.tokenDirectory()));
        const QString path = QDir(client.tokenDirectory()).filePath(QStringLiteral("session.json"));
        QVERIFY(QDir().mkdir(path));
        client.setAuthenticated(true);
        client.logout();
        QVERIFY(client.authenticated());
        QVERIFY(client.errorMessage().contains(QStringLiteral("not completed")));
        QVERIFY(QDir().rmdir(path));
    }

    void failedRevocationIsReported()
    {
        MockNetwork network;
        network.revokeStatus = 401;
        NextcloudClient client(nullptr, &network);
        client.m_davUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/");
        client.m_collectionUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/files/alice/");
        client.m_pendingUsername = QStringLiteral("alice");
        client.m_pendingPassword = QStringLiteral("dedicated-token");
        client.m_authorizationHeader = "Basic " + QByteArray("alice:dedicated-token").toBase64();
        client.m_tokenLogin = true;
        QVERIFY(client.saveCredentials());
        client.setAuthenticated(true);
        client.logout();
        QVERIFY(!client.authenticated());
        QVERIFY(!TokenStore(client.tokenDirectory()).exists());
        QTRY_VERIFY(client.errorMessage().contains(QStringLiteral("revocation failed")));
    }

    void schedulingErrorsShowPlatformDetails()
    {
        NextcloudClient client;
        client.reportBackgroundSchedulingError(
            RuntimeManager::Error(RuntimeManager::Error::InvalidParameters,
                                  QStringLiteral("Invalid task options")));
        QVERIFY(client.secureStorageWarning().contains(QStringLiteral("error 4")));
        QVERIFY(client.secureStorageWarning().contains(QStringLiteral("Invalid task options")));
        client.reportBackgroundSchedulingError(
            RuntimeManager::Error(RuntimeManager::Error::InvalidParameters));
        QVERIFY(client.secureStorageWarning().contains(QStringLiteral("without details")));
    }

    void schedulingUsesDeviceRuntimeLimit()
    {
        QTemporaryDir cache;
        QVERIFY(cache.isValid());
        NextcloudClient client;
        prepareSync(client, cache.path());
        client.m_tokenLogin = true;
        client.configureBackgroundTask();
        QCOMPARE(client.m_backgroundTask.maximumRunningTime(), 60);
        QCOMPARE(client.m_backgroundTask.interval(), 15 * 60);
        QVERIFY(client.m_backgroundTask.autostart());
    }

    void deletingRemoteFolderRemovesPinsAndDirectoryCache()
    {
        QTemporaryDir cache;
        QVERIFY(cache.isValid());
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, cache.path());
        QSettings settings;
        settings.setValue(client.accountSetting("offline/pins"),
                          QVariantMap{{QStringLiteral("folder"), true},
                                      {QStringLiteral("keep.txt"), false}});
        settings.sync();
        client.loadLocalState();
        QVERIFY(client.saveDirectoryListing(QStringLiteral("folder"), QVariantList()));
        QSignalSpy operationChanged(&client, SIGNAL(fileOperationInProgressChanged()));

        client.deleteRemoteFile(QStringLiteral("folder"), true);
        QVERIFY(client.fileOperationInProgress());
        QTRY_VERIFY(!client.fileOperationInProgress());

        QVERIFY(network.customVerbs.contains("DELETE"));
        const int request = network.customVerbs.indexOf("DELETE");
        QCOMPARE(network.urls.at(request).path(),
                 QStringLiteral("/nextcloud/remote.php/dav/files/alice/folder/"));
        QVERIFY(!client.m_cachedDirectories.contains(QStringLiteral("folder")));
        QVERIFY(!client.isPinned(QStringLiteral("folder/child.txt")));
        QVERIFY(client.isPinned(QStringLiteral("keep.txt")));
        QVERIFY(operationChanged.count() >= 2);
    }

    void failedRemoteDeleteKeepsOfflineData()
    {
        QTemporaryDir cache;
        QVERIFY(cache.isValid());
        MockNetwork network;
        network.mutationStatus = 403;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, cache.path());
        QSettings().setValue(client.accountSetting("offline/pins"),
                             QVariantMap{{QStringLiteral("keep.txt"), false}});
        QVERIFY(client.saveDirectoryListing(QStringLiteral("folder"), QVariantList()));
        client.deleteRemoteFile(QStringLiteral("keep.txt"), false);
        QTRY_VERIFY(!client.fileOperationInProgress());
        QVERIFY(client.m_cachedDirectories.contains(QStringLiteral("folder")));
        QVERIFY(client.isPinned(QStringLiteral("keep.txt")));
        QVERIFY(client.errorMessage().contains(QStringLiteral("HTTP 403")));
    }

    void renamingRemoteFolderMovesPinsAndInvalidatesDirectoryCache()
    {
        QTemporaryDir cache;
        QVERIFY(cache.isValid());
        MockNetwork network;
        network.mutationStatus = 201;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, cache.path());
        QSettings settings;
        settings.setValue(client.accountSetting("offline/pins"),
                          QVariantMap{{QStringLiteral("folder"), true}});
        settings.sync();
        client.loadLocalState();
        QVERIFY(client.saveDirectoryListing(QStringLiteral("folder"), QVariantList()));

        client.renameRemoteFile(QStringLiteral("folder"), QStringLiteral("renamed"), true);
        QTRY_VERIFY(!client.fileOperationInProgress());

        QVERIFY(network.customVerbs.contains("MOVE"));
        const int request = network.customVerbs.indexOf("MOVE");
        QCOMPARE(network.destinations.at(request),
                 QByteArray("https://cloud.example.test/nextcloud/remote.php/dav/files/alice/renamed/"));
        QCOMPARE(network.overwriteHeaders.at(request), QByteArray("F"));
        QVERIFY(client.isPinned(QStringLiteral("renamed")));
        QVERIFY(client.isPinned(QStringLiteral("renamed/child.txt")));
        QVERIFY(!client.isPinned(QStringLiteral("folder")));
        QVERIFY(!client.m_cachedDirectories.contains(QStringLiteral("folder")));
    }

    void unsafeRenameDoesNotSendRequest()
    {
        QTemporaryDir cache;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, cache.path());
        client.renameRemoteFile(QStringLiteral("folder/file.txt"),
                                QStringLiteral("../escape"), false);
        QVERIFY(network.urls.isEmpty());
        QVERIFY(client.errorMessage().contains(QStringLiteral("invalid")));
    }

    void quotaFetchHandlesLimitsAndFailures()
    {
        QTemporaryDir cache;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, cache.path());
        network.quotaBody = R"({"ocs":{"meta":{"status":"ok"},"data":{"quota":{"used":1024,"free":3072,"total":4096,"quota":4096}}}})";
        client.refreshQuota();
        QTRY_VERIFY(!client.m_quotaRequestInFlight);
        QCOMPARE(network.urls.first().toString(),
                 QStringLiteral("https://cloud.example.test/nextcloud/ocs/v1.php/cloud/users/alice"));
        QCOMPARE(network.ocsHeaders.first(), QByteArray("true"));
        QCOMPARE(client.storageQuota().value("used").toLongLong(), qlonglong(1024));
        QCOMPARE(client.storageQuota().value("available").toLongLong(), qlonglong(3072));
        QVERIFY(!client.storageQuota().value("unlimited").toBool());
        network.quotaBody = R"({"ocs":{"meta":{"status":"ok"},"data":{"quota":{"used":1024,"free":5000,"total":-3,"quota":-3}}}})";
        client.refreshQuota();
        QTRY_VERIFY(!client.m_quotaRequestInFlight);
        QVERIFY(client.storageQuota().value("unlimited").toBool());
        QCOMPARE(client.storageQuota().value("available").toLongLong(), qlonglong(5000));
        network.quotaStatus = 403;
        client.refreshQuota();
        QTRY_VERIFY(!client.m_quotaRequestInFlight);
        QVERIFY(client.storageQuota().isEmpty());
    }

    void coverUploadRemembersAccountFolder()
    {
        QTemporaryDir cache;
        NextcloudClient client;
        prepareSync(client, cache.path());
        QSettings settings;
        settings.remove(client.accountSetting("browser/lastActiveDirectory"));
        QCOMPARE(client.lastActiveDirectory(), QString());
        client.setLastActiveDirectory(QStringLiteral("folder/subfolder"));
        QCOMPARE(client.lastActiveDirectory(), QStringLiteral("folder/subfolder"));
        QSignalSpy requested(&client, SIGNAL(coverUploadRequested()));
        client.requestCoverUpload();
        QCOMPARE(requested.count(), 1);
        client.setLastActiveDirectory(QStringLiteral("../bad"));
        QCOMPARE(client.lastActiveDirectory(), QStringLiteral("folder/subfolder"));
        client.setFileOperationInProgress(true);
        client.requestCoverUpload();
        QCOMPARE(requested.count(), 1);
        settings.remove(client.accountSetting("browser/lastActiveDirectory"));
    }

    void uploadUsesConditionalPutAndShowsProgress()
    {
        QTemporaryDir cache;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, cache.path());
        QFile input(QDir(cache.path()).filePath("photo.txt"));
        QVERIFY(input.open(QIODevice::WriteOnly));
        QCOMPARE(input.write("test upload"), qint64(11));
        input.close();
        const QString urlPath = QStringLiteral("/nextcloud/remote.php/dav/files/alice/folder/photo.txt");
        network.heldPaths.insert(urlPath);
        client.uploadFile(QStringLiteral("folder"), QUrl::fromLocalFile(input.fileName()));
        QVERIFY(client.fileOperationInProgress());
        const int request = network.operations.indexOf(QNetworkAccessManager::PutOperation);
        QVERIFY(request >= 0);
        QCOMPARE(network.urls.at(request).path(), urlPath);
        QCOMPARE(network.conditions.at(request), QByteArray("*"));
        QCOMPARE(network.uploadedBody, QByteArray("test upload"));
        QCOMPARE(client.filesForPath(QStringLiteral("folder")).last().toMap()
                 .value(QStringLiteral("isUploading")).toBool(), true);
        network.heldReplies.value(urlPath)->uploadProgress(5, 10);
        QCOMPARE(client.uploadProgress().value(QStringLiteral("folder/photo.txt")).toDouble(), 0.5);
        network.heldReplies.value(urlPath)->complete();
        QTRY_VERIFY(!client.fileOperationInProgress());
        QVERIFY(client.uploadProgress().isEmpty());
        QVERIFY(client.m_uploadItem.isEmpty());
        QVERIFY(network.customVerbs.contains("PROPFIND"));
    }

    void uploadCollisionAndInvalidInputDoNotOverwrite()
    {
        QTemporaryDir cache;
        MockNetwork network;
        network.uploadStatus = 412;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, cache.path());
        QFile input(QDir(cache.path()).filePath("exists.txt"));
        QVERIFY(input.open(QIODevice::WriteOnly));
        input.write("data");
        input.close();
        client.uploadFile(QString(), QUrl::fromLocalFile(input.fileName()));
        QTRY_VERIFY(!client.fileOperationInProgress());
        QVERIFY(client.errorMessage().contains(QStringLiteral("already exists")));
        QVERIFY(client.uploadProgress().isEmpty());
        const int requests = network.urls.size();
        client.uploadFile(QString(), QUrl(QStringLiteral("https://elsewhere.test/exists.txt")));
        QCOMPARE(network.urls.size(), requests);
        QVERIFY(client.errorMessage().contains(QStringLiteral("valid")));
    }

    void downloadCopiesWithoutOverwriting()
    {
        QTemporaryDir cache;
        QTemporaryDir downloads;
        NextcloudClient client;
        prepareSync(client, cache.path());
        QFile source(QDir(cache.path()).filePath("source"));
        QVERIFY(source.open(QIODevice::WriteOnly));
        source.write("original");
        source.close();
        QFile existing(QDir(downloads.path()).filePath("file.txt"));
        QVERIFY(existing.open(QIODevice::WriteOnly));
        existing.write("keep");
        existing.close();
        QString result;
        QVERIFY(client.copyToDownloads(source.fileName(), QStringLiteral("file.txt"),
                                       downloads.path(), &result));
        QCOMPARE(QFileInfo(result).fileName(), QStringLiteral("file (1).txt"));
        QFile copy(result);
        QVERIFY(copy.open(QIODevice::ReadOnly));
        QCOMPARE(copy.readAll(), QByteArray("original"));
        QVERIFY(existing.open(QIODevice::ReadOnly));
        QCOMPARE(existing.readAll(), QByteArray("keep"));
        QVERIFY(QFileInfo::exists(source.fileName()));
        QVERIFY(!client.copyToDownloads(source.fileName(), QStringLiteral("file.txt"),
                                        QDir(downloads.path()).filePath("missing"), &result));
    }

    void downloadsRemoteFileToDeviceWithoutChangingCache()
    {
        QTemporaryDir cache;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, cache.path());
        QStandardPaths::setTestModeEnabled(true);
        const QString downloads = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
        QVERIFY(!downloads.isEmpty());
        QVERIFY(QDir().mkpath(downloads));
        const QString name = QFileInfo(cache.path()).fileName() + QStringLiteral(".txt");
        const QString remote = QStringLiteral("/nextcloud/remote.php/dav/files/alice/") + name;
        network.downloads.insert(remote, QByteArray("remote contents"));
        client.downloadToDevice(name);
        const QString destination = QDir(downloads).filePath(name);
        QTRY_VERIFY(QFileInfo::exists(destination));
        QFile downloaded(destination);
        QVERIFY(downloaded.open(QIODevice::ReadOnly));
        QCOMPARE(downloaded.readAll(), QByteArray("remote contents"));
        downloaded.close();
        QVERIFY(QFile::remove(destination));
        QVERIFY(client.errorMessage().isEmpty());
        QStandardPaths::setTestModeEnabled(false);
    }

    void savesSharedFileToDownloadsOffline()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString name = QFileInfo(root.path()).fileName() + QStringLiteral(".txt");
        QFile local(QDir(client.m_sharedRoot).filePath(name));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("local edit"), qint64(10));
        local.close();
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("earlier", QCryptographicHash::Sha256).toHex();
        state.files.insert(name, baseline);
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error));
        QStandardPaths::setTestModeEnabled(true);
        const QString downloads = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
        QVERIFY(QDir().mkpath(downloads));
        client.setRestoreOffline(true);
        client.downloadToDevice(name);
        QFile saved(QDir(downloads).filePath(name));
        QVERIFY(saved.open(QIODevice::ReadOnly));
        QCOMPARE(saved.readAll(), QByteArray("local edit"));
        saved.close();
        QVERIFY(saved.remove());
        QVERIFY(network.urls.isEmpty());
        QVERIFY(client.errorMessage().isEmpty());
        QStandardPaths::setTestModeEnabled(false);
    }

    void fileListingsIdentifySharesWhenServerProvidesOwnerData()
    {
        QTemporaryDir cache;
        NextcloudClient client;
        prepareSync(client, cache.path());
        const QByteArray listing(
            "<d:multistatus xmlns:d='DAV:' xmlns:oc='http://owncloud.org/ns' "
            "xmlns:nc='http://nextcloud.org/ns'>"
            "<d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href>"
            "<d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop>"
            "<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>"
            "<d:response><d:href>/nextcloud/remote.php/dav/files/alice/shared-by-me.pdf</d:href>"
            "<d:propstat><d:prop><d:resourcetype/><d:getcontenttype>application/pdf</d:getcontenttype>"
            "<oc:owner-id>alice</oc:owner-id><oc:share-types><oc:share-type>0</oc:share-type></oc:share-types>"
            "</d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>"
            "<d:response><d:href>/nextcloud/remote.php/dav/files/alice/shared-with-me.txt</d:href>"
            "<d:propstat><d:prop><d:resourcetype/><d:getcontenttype>text/plain</d:getcontenttype>"
            "<oc:owner-id>bob</oc:owner-id><oc:share-types><oc:share-type>0</oc:share-type></oc:share-types>"
            "</d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>"
            "</d:multistatus>");
        QVariantList files;
        QString failure;
        QVERIFY2(client.parseFiles(listing, QString(), &files, &failure),
                 qPrintable(failure));
        QCOMPARE(files.size(), 2);
        const QVariantMap sharedByMe = files.at(0).toMap();
        const QVariantMap sharedWithMe = files.at(1).toMap();
        QCOMPARE(sharedByMe.value(QStringLiteral("shareDirection")).toString(),
                 QStringLiteral("shared-by-me"));
        QCOMPARE(sharedByMe.value(QStringLiteral("contentType")).toString(),
                 QStringLiteral("application/pdf"));
        QCOMPARE(sharedWithMe.value(QStringLiteral("shareDirection")).toString(),
                 QStringLiteral("shared-with-me"));
    }

    void cleanLoginDoesNotStartForegroundSync()
    {
        QTemporaryDir cache;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, cache.path());
        client.m_tokenLogin = true;
        client.m_pendingUsername = QStringLiteral("alice");
        client.m_pendingPassword = QStringLiteral("test-token");
        QSettings().setValue(client.accountSetting("offline/syncComplete"), true);
        client.updateBackgroundTaskState(RuntimeManager::Task::Waiting);
        QSignalSpy finished(&client, SIGNAL(syncFinished(bool)));
        client.finishLogin(true);
        QTest::qWait(100);
        QVERIFY(network.urls.isEmpty());
        QVERIFY(!client.syncing());
        QVERIFY(!client.backgroundSyncing());
        QVERIFY(!client.m_pinReconcileTimer.isActive());
        QCOMPARE(finished.count(), 0);
    }

    void idleAndStaleMarkersDoNotAppearActive()
    {
        QTemporaryDir cache;
        NextcloudClient client;
        prepareSync(client, cache.path());
        QSignalSpy refresh(&client, SIGNAL(listingRefreshRequested()));
        QSettings settings;
        settings.setValue(client.accountSetting("offline/backgroundProgress"),
                          QVariantMap{{QStringLiteral("folder/file.txt"), 0.5}});
        client.updateBackgroundTaskState(RuntimeManager::Task::Waiting);
        QVERIFY(!client.backgroundSyncing());
        client.updateBackgroundTaskState(RuntimeManager::Task::Running);
        QVERIFY(!client.backgroundSyncing());
        settings.setValue(client.accountSetting("offline/syncInProgress"), true);
        settings.sync();
        client.readBackgroundProgress();
        QVERIFY(!client.backgroundSyncing());
        client.updateBackgroundTaskState(RuntimeManager::Task::Waiting);
        QVERIFY(!settings.value(client.accountSetting("offline/syncInProgress")).toBool());
        QCOMPARE(refresh.count(), 1);
        QVERIFY(client.offlineSyncFailed());
        QVERIFY(!client.offlineListSynced());
        QVERIFY(client.syncStatus().contains(QStringLiteral("may have been interrupted")));
    }

    void inheritedPinCannotBeRemovedIndividually()
    {
        QTemporaryDir cache;
        QVERIFY(cache.isValid());
        NextcloudClient client;
        prepareSync(client, cache.path());
        client.togglePin(QStringLiteral("folder/child.txt"), false);
        QVERIFY(client.isPinned(QStringLiteral("folder/child.txt")));
        QVERIFY(!client.isExplicitlyPinned(QStringLiteral("folder/child.txt")));
        QVERIFY(client.errorMessage().contains(QStringLiteral("parent folder")));
        QCOMPARE(client.pinMap().size(), 1);
    }

    void downloadProgressTracksBytesAndCancellation()
    {
        QTemporaryDir cache;
        MockNetwork network;
        const QString path = QStringLiteral("folder/open.txt");
        const QString remote = QStringLiteral("/nextcloud/remote.php/dav/files/alice/") + path;
        const QString target = QDir(cache.path()).filePath(QStringLiteral("download"));
        network.downloads.insert(remote, "hello");
        network.heldPaths.insert(remote);
        NextcloudClient client(nullptr, &network);
        prepareSync(client, cache.path());
        const auto finished = [](bool, const QString &, bool, const QByteArray &, bool) {};
        client.downloadFile(path, QStringLiteral("open.txt"), target, QByteArray(), finished);
        QTRY_COMPARE(client.downloadProgress().value(path).toDouble(), 0.5);
        client.logout();
        QVERIFY(client.downloadProgress().isEmpty());
        QVERIFY(!QFileInfo::exists(target));

        prepareSync(client, cache.path());
        network.unknownLengthPaths.insert(remote);
        client.downloadFile(path, QStringLiteral("open.txt"), target, QByteArray(), finished);
        QTRY_VERIFY(client.downloadProgress().contains(path));
        QTest::qWait(10);
        QCOMPARE(client.downloadProgress().value(path).toDouble(), -1.0);
        client.logout();
        QVERIFY(client.downloadProgress().isEmpty());
        QVERIFY(!QFileInfo::exists(target));
    }

};

QTEST_MAIN(TokenLoginTests)
#include "tokenlogin_tests.moc"

#include "nextcloudclient.h"
#include "sharedsnapshot.h"
#include "tokenstore.h"

#include <QDesktopServices>
#include <QBuffer>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QJsonDocument>
#include <QLockFile>
#include <QNetworkReply>
#include <QProcess>
#include <QProcessEnvironment>
#include <QQuickImageProvider>
#include <QSaveFile>
#include <QSemaphore>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QTimer>
#include <QtConcurrentRun>
#include <QtTest>

#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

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
    void setContentType(const QString &value)
    {
        setHeader(QNetworkRequest::ContentTypeHeader, value);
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
    bool rejectCollectionEtags = false;
    int quotaStatus = 200;
    QByteArray quotaBody;
    bool mockProfile = false;
    QByteArray profileBody;
    QByteArray avatarBody;
    int profileStatus = 200;
    int avatarStatus = 200;
    bool foreignPoll = false;
    QString principalUserId = QStringLiteral("alice");
    QList<QUrl> urls;
    QList<QByteArray> authorizations;
    QList<Operation> operations;
    QByteArray listingBody;
    QHash<QString, QByteArray> listingBodies;
    QHash<QString, QList<QByteArray>> listingSequences;
    QHash<QString, QByteArray> listingBodiesAfterDelete;
    QHash<QString, int> listingStatuses;
    QHash<QString, QList<int>> listingStatusSequences;
    QHash<QString, int> mutationStatuses;
    bool hasSuccessfulDelete = false;
    QHash<QString, QByteArray> downloads;
    QSet<QString> failedDownloads;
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
    bool storeIndependentBranches = false;
    bool loseIndependentBranchResponse = false;
    bool failIndependentBranchVerification = false;
    bool holdIndependentBranch = false;
    bool changeIndependentBranchContent = false;
    QHash<QString, QByteArray> independentBranches;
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
        if (mockProfile && path.endsWith(QStringLiteral("/ocs/v2.php/cloud/user"))) {
            response = profileStatus;
            body = profileBody;
        } else if (mockProfile && path.endsWith(QStringLiteral("/index.php/avatar/alice/64"))) {
            response = avatarStatus;
            body = avatarBody;
        } else if (path.endsWith(QStringLiteral("/ocs/v1.php/cloud/users/alice"))) {
            response = quotaStatus;
            body = quotaBody;
        } else if (operation == PutOperation) {
            response = uploadStatus;
            if (outgoingData)
                uploadedBody = outgoingData->readAll();
            if (storeIndependentBranches && path.contains(QStringLiteral(".conflict-"))) {
                if (independentBranches.contains(path)) {
                    response = 412;
                } else {
                    independentBranches.insert(path, uploadedBody);
                    downloads.insert(path, uploadedBody);
                    if (changeIndependentBranchContent)
                        downloads.insert(path, "foreign");
                    etags.insert(path, "\"branch\"");
                    response = loseIndependentBranchResponse ? 0 : 201;
                }
            }
        } else if (customVerb == "MKCOL") {
            response = mkdirStatus;
        } else if (customVerb == "DELETE" || customVerb == "MOVE") {
            response = mutationStatuses.value(path, mutationStatus);
            if (rejectCollectionEtags && customVerb == "DELETE"
                && path.endsWith(QLatin1Char('/'))
                && !request.rawHeader("If-Match").isEmpty()
                && request.rawHeader("If-Match") != "*")
                response = 412;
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
            if (failedDownloads.contains(path)
                || (failIndependentBranchVerification && independentBranches.contains(path))) {
                response = 0;
            } else if (!etags.value(path).isEmpty()
                && request.rawHeader("If-None-Match") == etags.value(path)) {
                response = 304;
            } else {
                response = 200;
                body = downloads.value(path);
            }
        } else if (status == 200) {
            response = !listingStatusSequences[path].isEmpty()
                ? listingStatusSequences[path].takeFirst() : listingStatuses.value(path, 207);
            body = !listingSequences[path].isEmpty() ? listingSequences[path].takeFirst()
                : hasSuccessfulDelete && listingBodiesAfterDelete.contains(path)
                ? listingBodiesAfterDelete.value(path)
                : listingBodies.contains(path) ? listingBodies.value(path)
                : listingBody.isEmpty()
                ? R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)"
                : listingBody;
        }
        const bool hold = heldPaths.contains(path)
            || (holdIndependentBranch && operation == PutOperation
                && path.contains(QStringLiteral(".conflict-")));
        MockReply *reply = new MockReply(request, response, body, hold,
                                         unknownLengthPaths.contains(path), etags.value(path), this);
        if (mockProfile && path.endsWith(QStringLiteral("/index.php/avatar/alice/64")))
            reply->setContentType(QStringLiteral("image/png"));
        if (hold)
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

    bool rememberCopy(NextcloudClient &client, const QString &path, const QString &directory,
                      const QByteArray &etag, QString *error)
    {
        QByteArray hash;
        return SharedSnapshot::hashVerifiedFile(directory, QFileInfo(path).fileName(), &hash, error)
            && client.saveIndependentCopy(path, directory, etag, hash, error);
    }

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
    void refreshDirectoryReportsRequestResult()
    {
        QTemporaryDir cache;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, cache.path());
        QObject requester;
        QSignalSpy finished(&client, SIGNAL(directoryRefreshFinished(QObject*,int,bool)));
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        client.refreshDirectory(QString(), &requester, 1);
        QTRY_COMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).value<QObject *>(), &requester);
        QCOMPARE(finished.at(0).at(1).toInt(), 1);
        QVERIFY(finished.at(0).at(2).toBool());
        network.status = 500;
        client.refreshDirectory(QString(), &requester, 2);
        QTRY_COMPARE(finished.count(), 2);
        QCOMPARE(finished.at(1).at(1).toInt(), 2);
        QVERIFY(!finished.at(1).at(2).toBool());
        QVERIFY(!client.errorMessage().isEmpty());
        client.setRestoreOffline(true);
        const int requestCount = network.urls.size();
        client.refreshDirectory(QString(), &requester, 3);
        QCOMPARE(finished.count(), 3);
        QVERIFY(!finished.at(2).at(2).toBool());
        QCOMPARE(network.urls.size(), requestCount);
    }

    void profileLoadsNameAndAvatarAndClearsOnAccountChange()
    {
        QTemporaryDir cache;
        MockNetwork network;
        network.mockProfile = true;
        network.avatarStatus = 201;
        network.profileBody = R"({"ocs":{"meta":{"status":"ok"},"data":{"display-name":"Alice Example"}}})";
        QImage picture(32, 32, QImage::Format_ARGB32);
        picture.fill(Qt::red);
        QBuffer buffer(&network.avatarBody);
        QVERIFY(buffer.open(QIODevice::WriteOnly));
        QVERIFY(picture.save(&buffer, "PNG"));
        buffer.close();

        NextcloudClient client(nullptr, &network);
        prepareSync(client, cache.path());
        client.resetProfile(QStringLiteral("alice"));
        QScopedPointer<QQuickImageProvider> provider(client.takeProfileAvatarImageProvider());
        QVERIFY(provider);
        client.loadProfile();
        QTRY_COMPARE(client.profileDisplayName(), QStringLiteral("Alice Example"));
        QTRY_VERIFY(!client.profileAvatarUrl().isEmpty());
        const QString avatarId = client.profileAvatarUrl().path().mid(1);
        QCOMPARE(provider->requestImage(avatarId, nullptr, QSize()).pixelColor(0, 0), QColor(Qt::red));
        QCOMPARE(network.urls.size(), 2);
        QCOMPARE(network.urls.at(0).path(), QStringLiteral("/nextcloud/ocs/v2.php/cloud/user"));
        QCOMPARE(network.urls.at(1).path(), QStringLiteral("/nextcloud/index.php/avatar/alice/64"));
        QCOMPARE(network.ocsHeaders.at(0), QByteArray("true"));
        QCOMPARE(network.authorizations.at(0), QByteArray("Basic dGVzdA=="));
        QCOMPARE(network.authorizations.at(1), QByteArray("Basic dGVzdA=="));

        client.resetProfile(QStringLiteral("bob"));
        QCOMPARE(client.profileDisplayName(), QStringLiteral("bob"));
        QVERIFY(client.profileAvatarUrl().isEmpty());
        QVERIFY(provider->requestImage(avatarId, nullptr, QSize()).isNull());
    }

    void profileFailureKeepsSessionAndLoginFallback()
    {
        QTemporaryDir cache;
        MockNetwork network;
        network.mockProfile = true;
        network.profileBody = "not json";
        network.avatarBody = "not an image";
        NextcloudClient client(nullptr, &network);
        prepareSync(client, cache.path());
        client.resetProfile(QStringLiteral("alice"));
        client.loadProfile();
        QTRY_VERIFY(client.m_profileInfoReply.isNull());
        QTRY_VERIFY(client.m_profileAvatarReply.isNull());
        QCOMPARE(client.profileDisplayName(), QStringLiteral("alice"));
        QVERIFY(client.profileAvatarUrl().isEmpty());
        QVERIFY(client.authenticated());
    }

    void staleProfileRepliesCannotChangeAnotherAccount()
    {
        QTemporaryDir cache;
        MockNetwork network;
        network.mockProfile = true;
        network.profileBody = R"({"ocs":{"meta":{"status":"ok"},"data":{"display-name":"Old Account"}}})";
        const QString infoPath = QStringLiteral("/nextcloud/ocs/v2.php/cloud/user");
        const QString avatarPath = QStringLiteral("/nextcloud/index.php/avatar/alice/64");
        network.heldPaths.insert(infoPath);
        network.heldPaths.insert(avatarPath);
        NextcloudClient client(nullptr, &network);
        prepareSync(client, cache.path());
        client.resetProfile(QStringLiteral("alice"));
        client.loadProfile();
        QTRY_VERIFY(network.heldReplies.contains(infoPath));
        QTRY_VERIFY(network.heldReplies.contains(avatarPath));
        client.resetProfile(QStringLiteral("bob"));
        QCOMPARE(client.profileDisplayName(), QStringLiteral("bob"));
        QVERIFY(client.profileAvatarUrl().isEmpty());
        QVERIFY(client.m_profileInfoReply.isNull());
        QVERIFY(client.m_profileAvatarReply.isNull());
    }

    void successfulSyncStatusDoesNotRequestNotification()
    {
        NextcloudClient client;
        QSignalSpy notifications(&client, &NextcloudClient::syncStatusNotificationRequested);
        client.setSyncStatus(QStringLiteral("Synchronization completed"), false);
        QCOMPARE(client.syncStatus(), QStringLiteral("Synchronization completed"));
        QCOMPARE(notifications.count(), 0);
        client.setSyncStatus(QStringLiteral("Changes need review"));
        QCOMPARE(notifications.count(), 1);
        QCOMPARE(notifications.takeFirst().at(0).toString(),
                 QStringLiteral("Changes need review"));

        client.m_accountId = QStringLiteral("test-account");
        QSettings settings;
        settings.setValue(client.accountSetting(QStringLiteral("shared/lastChecked")),
                          QStringLiteral("2025-01-01T12:00:00Z"));
        settings.setValue(client.accountSetting(QStringLiteral("shared/detectedChanges")), 0);
        settings.sync();
        client.readBackgroundSharedStatus();
        QCOMPARE(notifications.count(), 0);
        QVERIFY(!client.sharedReviewRequired());
        settings.setValue(client.accountSetting(QStringLiteral("shared/detectedChanges")), 2);
        settings.sync();
        client.readBackgroundSharedStatus();
        QCOMPARE(notifications.count(), 1);
        QVERIFY(client.sharedReviewRequired());
    }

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

    void sharedScanCreatesNewPlaceholdersWithoutReview()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/new.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy refresh(&client, &NextcloudClient::listingRefreshRequested);
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY(refresh.count() > 0);
        QCOMPARE(review.count(), 0);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        QVERIFY(client.sharedSyncChanges().isEmpty());
        QVERIFY(QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("new.txt.aurooo"))));
    }

    void restoresMissingRootWhenOnlyEmptyDirectoriesWereRecorded()
    {
        QTemporaryDir root;
        MockNetwork network;
        network.heldPaths.insert(QStringLiteral("/nextcloud/remote.php/dav/files/alice/"));
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        SharedState::State state;
        state.directories.insert(QStringLiteral("folder"));
        state.directories.insert(QStringLiteral("folder/nested"));
        QString error;
        QVERIFY2(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                   client.m_accountId, state, &error), qPrintable(error));
        client.previewSharedSync();
        QVERIFY(QFileInfo(QDir(client.m_sharedRoot).filePath(QStringLiteral("folder/nested"))).isDir());
        QVERIFY(!QFileInfo::exists(QDir(client.m_cacheRoot).filePath(
            QStringLiteral("shared-directory-recovery"))));
        QTRY_VERIFY(network.heldReplies.contains(QStringLiteral("/nextcloud/remote.php/dav/files/alice/")));
        network.heldReplies.value(QStringLiteral("/nextcloud/remote.php/dav/files/alice/"))->abort();
        QTRY_VERIFY(!client.m_sharedScanBusy);
    }

    void missingRootWithRecordedFilesRemainsProtected()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.etag = "\"v1\"";
        baseline.hash = QByteArray(64, 'a');
        state.files.insert(QStringLiteral("file.txt"), baseline);
        QString error;
        QVERIFY2(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                   client.m_accountId, state, &error), qPrintable(error));
        client.previewSharedSync();
        QVERIFY(!QFileInfo::exists(client.m_sharedRoot));
        QVERIFY(!client.errorMessage().isEmpty());
        QVERIFY(!client.m_sharedScanBusy);
    }

    void resumesInterruptedDirectoryRecovery()
    {
        QTemporaryDir root;
        MockNetwork network;
        network.heldPaths.insert(QStringLiteral("/nextcloud/remote.php/dav/files/alice/"));
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(QDir(client.m_sharedRoot).filePath(QStringLiteral("folder"))));
        SharedState::State state;
        state.directories.insert(QStringLiteral("folder"));
        state.directories.insert(QStringLiteral("folder/nested"));
        QString error;
        QVERIFY2(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                   client.m_accountId, state, &error), qPrintable(error));
        QFile marker(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-directory-recovery")));
        QVERIFY(marker.open(QIODevice::WriteOnly));
        marker.close();
        client.previewSharedSync();
        QVERIFY(QFileInfo(QDir(client.m_sharedRoot).filePath(QStringLiteral("folder/nested"))).isDir());
        QVERIFY(!marker.exists());
        QTRY_VERIFY(network.heldReplies.contains(QStringLiteral("/nextcloud/remote.php/dav/files/alice/")));
        network.heldReplies.value(QStringLiteral("/nextcloud/remote.php/dav/files/alice/"))->abort();
        QTRY_VERIFY(!client.m_sharedScanBusy);
    }

    void createsPlaceholdersWhileServerScanIsRunning()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString base = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        network.listingBodies.insert(base,
            R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"root"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/first.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"folder"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)");
        network.heldPaths.insert(base + QStringLiteral("folder/"));
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        client.previewSharedSync();
        const QString placeholder = QDir(client.m_sharedRoot).filePath(QStringLiteral("first.txt.aurooo"));
        QTRY_VERIFY(QFileInfo::exists(placeholder));
        QTRY_VERIFY(network.heldReplies.contains(base + QStringLiteral("folder/")));
        QVERIFY(client.m_sharedScanBusy);
        network.heldReplies.value(base + QStringLiteral("folder/"))->abort();
        QTRY_VERIFY(!client.m_sharedScanBusy);
        QVERIFY(!client.errorMessage().isEmpty());
        SharedState::State state;
        QString error;
        QCOMPARE(SharedState::load(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                   client.m_accountId, &state, &error), SharedState::Loaded);
        QVERIFY(state.files.contains(QStringLiteral("first.txt")));
        QVERIFY(!state.remoteIndexValid);
    }

    void streamsThousandPlaceholdersBeforeScanCompletes()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString base = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        QByteArray listing = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"root"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>)";
        for (int i = 0; i < 1000; ++i) {
            listing += "<d:response><d:href>" + base.toUtf8() + QByteArray::number(i)
                + ".txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>\"v1\""
                  "</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status>"
                  "</d:propstat></d:response>";
        }
        listing += R"(<d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"folder"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        network.listingBodies.insert(base, listing);
        const QString held = base + QStringLiteral("folder/");
        network.heldPaths.insert(held);
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QElapsedTimer elapsed;
        elapsed.start();
        client.previewSharedSync();
        QTRY_VERIFY(network.heldReplies.contains(held));
        QVERIFY(client.m_sharedScanBusy);
        QCOMPARE(QDir(client.m_sharedRoot).entryList(QStringList{QStringLiteral("*.aurooo")},
                                                      QDir::Files).size(), 1000);
        qInfo("Created 1000 placeholders in %lld ms on the test filesystem.",
              static_cast<long long>(elapsed.elapsed()));
        network.heldReplies.value(held)->abort();
        QTRY_VERIFY(!client.m_sharedScanBusy);
        QVERIFY(!client.errorMessage().isEmpty());
    }

    void sharedScanVisitsOnlyChangedServerBranch()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString base = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        network.listingBodies.insert(base,
            R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"root2"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/a/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"a1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/b/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"b2"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)");
        network.listingBodies.insert(base + QStringLiteral("b/"),
            R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/b/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"b2"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/b/new.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"new"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)");
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        SharedState::State initial;
        initial.remoteIndexValid = true;
        initial.remoteRootEtag = "\"root1\"";
        initial.remoteDirectories.insert(QStringLiteral("a"), SyncPlanner::Remote("\"a1\""));
        initial.remoteDirectories.insert(QStringLiteral("b"), SyncPlanner::Remote("\"b1\""));
        initial.remoteFiles.insert(QStringLiteral("a/keep.txt"), SyncPlanner::Remote("\"keep\""));
        initial.remoteFiles.insert(QStringLiteral("b/old.txt"), SyncPlanner::Remote("\"old\""));
        QString error;
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QVERIFY2(SharedState::save(statePath, client.m_accountId, initial, &error), qPrintable(error));
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY(network.urls.contains(client.remoteUrl(QStringLiteral("b"), true)));
        QVERIFY(!network.urls.contains(client.remoteUrl(QStringLiteral("a"), true)));
        SharedState::State result;
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &result, &error), SharedState::Loaded);
        QVERIFY(result.remoteFiles.contains(QStringLiteral("a/keep.txt")));
        QVERIFY(result.remoteFiles.contains(QStringLiteral("b/new.txt")));
        QVERIFY(!result.remoteFiles.contains(QStringLiteral("b/old.txt")));
        QCOMPARE(result.remoteRootEtag, QByteArray("\"root2\""));
    }

    void deletionIsReviewedAndRecheckedWithoutAnotherTreeScan_data()
    {
        QTest::addColumn<int>("checkStatus");
        QTest::newRow("still deleted") << 404;
        QTest::newRow("reappeared") << 207;
        QTest::newRow("server error") << 500;
    }

    void deletionIsReviewedAndRecheckedWithoutAnotherTreeScan()
    {
        QFETCH(int, checkStatus);
        QTemporaryDir root;
        MockNetwork network;
        const QString base = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"root"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/new.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"new"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        network.listingStatuses.insert(base + QStringLiteral("old.txt"), checkStatus);
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QFile old(QDir(client.m_sharedRoot).filePath(QStringLiteral("old.txt")));
        QVERIFY(old.open(QIODevice::WriteOnly));
        QCOMPARE(old.write("local data"), qint64(10));
        old.close();
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"old\"";
        baseline.hash = QCryptographicHash::hash("local data", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("old.txt"), baseline);
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        QVERIFY(QFileInfo::exists(old.fileName()));
        QVERIFY(QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("new.txt.aurooo"))));
        QCOMPARE(client.sharedSyncChanges().size(), 1);
        QCOMPARE(client.sharedSyncChanges().first().toMap().value(QStringLiteral("action")).toString(),
                 QStringLiteral("delete-local"));
        const int requestCount = network.urls.size();
        client.confirmSharedSync();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QCOMPARE(network.urls.size(), requestCount + (checkStatus == 404 ? 2 : 1));
        QCOMPARE(network.urls.last().path(), base + QStringLiteral("old.txt"));
        QCOMPARE(QFileInfo::exists(old.fileName()), checkStatus != 404);
        if (checkStatus != 404)
            QVERIFY(!client.errorMessage().isEmpty());
    }

    void deletionRechecksAgainImmediatelyBeforeRemovingLocalFile()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString path = QStringLiteral("/nextcloud/remote.php/dav/files/alice/old.txt");
        network.listingStatusSequences.insert(path, QList<int>{404, 207});
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QFile old(QDir(client.m_sharedRoot).filePath(QStringLiteral("old.txt")));
        QVERIFY(old.open(QIODevice::WriteOnly));
        QCOMPARE(old.write("local data"), qint64(10));
        old.close();
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"old\"";
        baseline.hash = QCryptographicHash::hash("local data", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("old.txt"), baseline);
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        client.confirmSharedSync();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QVERIFY(QFileInfo::exists(old.fileName()));
        QVERIFY(!client.errorMessage().isEmpty());
        QCOMPARE(network.listingStatusSequences.value(path).size(), 0);
    }

    void backgroundSyncDownloadsPinnedFile()
    {
        QTemporaryDir root;
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"root"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/pinned.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/pinned.txt");
        network.downloads.insert(url, "background contents");
        network.etags.insert(url, "\"v1\"");
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QSettings().setValue(client.accountSetting("offline/pins"),
                             QVariantMap{{QStringLiteral("pinned.txt"), false}});
        client.m_isBackgroundSync = true;
        QSignalSpy finished(&client, &NextcloudClient::syncFinished);
        client.previewSharedSync();
        QTRY_COMPARE(finished.count(), 1);
        QVERIFY(finished.first().first().toBool());
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("pinned.txt")));
        QVERIFY(local.open(QIODevice::ReadOnly));
        QCOMPARE(local.readAll(), QByteArray("background contents"));
        QVERIFY(!QFileInfo::exists(local.fileName() + QStringLiteral(".aurooo")));
    }

    void unchangedServerTreeStillFindsOfflineLocalEdits()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString base = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"root"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"dir"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        const QString url = base + QStringLiteral("folder/file.txt");
        network.etags.insert(url, "\"uploaded\"");
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(QDir(client.m_sharedRoot).filePath(QStringLiteral("folder"))));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("folder/file.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("offline edit"), qint64(12));
        local.close();
        SharedState::State state;
        state.directories.insert(QStringLiteral("folder"));
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("folder/file.txt"), baseline);
        state.remoteIndexValid = true;
        state.remoteRootEtag = "\"root\"";
        state.remoteDirectories.insert(QStringLiteral("folder"), SyncPlanner::Remote("\"dir\""));
        state.remoteFiles.insert(QStringLiteral("folder/file.txt"), SyncPlanner::Remote("\"v1\""));
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error));
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        const int upload = network.operations.lastIndexOf(QNetworkAccessManager::PutOperation);
        QVERIFY(upload >= 0);
        QCOMPARE(network.matchConditions.at(upload), QByteArray("\"v1\""));
        QCOMPARE(network.uploadedBody, QByteArray("offline edit"));
        QVERIFY(!network.urls.contains(client.remoteUrl(QStringLiteral("folder"), true)));
    }

    void runningClientTracksOnlyChangedLocalFiles()
    {
        QTemporaryDir root;
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"root"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.etags.insert(url, "\"v2\"");
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString filePath = QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt"));
        QFile file(filePath);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("old"), qint64(3));
        file.close();
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("file.txt"), baseline);
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error));
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        QVERIFY(client.m_localMonitor != nullptr);
        const std::shared_ptr<SharedLocalMonitor> original = client.m_localMonitor;
        QSaveFile replacement(filePath);
        QVERIFY(replacement.open(QIODevice::WriteOnly));
        QCOMPARE(replacement.write("edited"), qint64(6));
        QVERIFY(replacement.commit());
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        QCOMPARE(client.m_localMonitor.get(), original.get());
        const int upload = network.operations.lastIndexOf(QNetworkAccessManager::PutOperation);
        QVERIFY(upload >= 0);
        QCOMPARE(network.matchConditions.at(upload), QByteArray("\"v1\""));
        QCOMPARE(network.uploadedBody, QByteArray("edited"));
    }

    void lostDirectoryWatchFallsBackToFullLocalScan()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString base = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        network.listingBodies.insert(base, R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"root"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"folder"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)");
        network.listingBodies.insert(base + QStringLiteral("folder/"), R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"folder"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)");
        network.etags.insert(base + QStringLiteral("new.txt"), "\"new\"");
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(QDir(client.m_sharedRoot).filePath(QStringLiteral("folder"))));
        SharedState::State state;
        state.directories.insert(QStringLiteral("folder"));
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error));
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        QVERIFY(client.m_localMonitor != nullptr);
        const std::shared_ptr<SharedLocalMonitor> original = client.m_localMonitor;
        QVERIFY(QDir(client.m_sharedRoot).rmdir(QStringLiteral("folder")));
        QVERIFY(QDir(client.m_sharedRoot).mkdir(QStringLiteral("folder")));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("new.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("new"), qint64(3));
        local.close();
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        QVERIFY(client.m_localMonitor != nullptr);
        QVERIFY(client.m_localMonitor.get() != original.get());
        QCOMPARE(network.uploadedBody, QByteArray("new"));
    }

    void periodicFullScanDetectsMemoryMappedEdit()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"root"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        network.etags.insert(url, "\"v2\"");
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString path = QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("old"), qint64(3));
        file.close();
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("file.txt"), baseline);
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error));
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        const std::shared_ptr<SharedLocalMonitor> original = client.m_localMonitor;
        QVERIFY(original != nullptr);
        const int fd = ::open(QFile::encodeName(path).constData(), O_RDWR | O_CLOEXEC);
        QVERIFY(fd >= 0);
        void *mapping = ::mmap(nullptr, 3, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        QVERIFY(mapping != MAP_FAILED);
        std::memcpy(mapping, "new", 3);
        QCOMPARE(::msync(mapping, 3, MS_SYNC), 0);
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QCOMPARE(client.m_localMonitor.get(), original.get());
        QVERIFY(network.uploadedBody.isEmpty());
        client.m_localFullScanIntervalMs = 0;
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        QVERIFY(client.m_localMonitor.get() != original.get());
        QCOMPARE(network.uploadedBody, QByteArray("new"));
        QCOMPARE(::munmap(mapping, 3), 0);
        QCOMPARE(::close(fd), 0);
    }

    void hardLinkEditAndServerChangePreserveBoth_data()
    {
        QTest::addColumn<bool>("remoteChanged");
        QTest::newRow("local edit") << false;
        QTest::newRow("concurrent edit") << true;
    }

    void hardLinkEditAndServerChangePreserveBoth()
    {
        QFETCH(bool, remoteChanged);
        QTemporaryDir root;
        MockNetwork network;
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"root1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString path = QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt"));
        const QString external = QDir(root.path()).filePath(QStringLiteral("external"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("old"), qint64(3));
        file.close();
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("file.txt"), baseline);
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error));
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        QCOMPARE(::link(QFile::encodeName(path).constData(),
                        QFile::encodeName(external).constData()), 0);
        QFile externalFile(external);
        QVERIFY(externalFile.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(externalFile.write("local edit"), qint64(10));
        externalFile.close();
        if (remoteChanged) {
            network.listingBody.replace("\"root1\"", "\"root2\"");
            network.listingBody.replace("\"v1\"", "\"v2\"");
            network.downloads.insert(url, "server edit");
            network.storeIndependentBranches = true;
        }
        network.etags.insert(url, "\"v2\"");
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        QVERIFY(file.open(QIODevice::ReadOnly));
        if (!remoteChanged) {
            QCOMPARE(file.readAll(), QByteArray("local edit"));
            QCOMPARE(network.uploadedBody, QByteArray("local edit"));
            return;
        }
        QCOMPARE(file.readAll(), QByteArray("server edit"));
        const QStringList copies = QDir(client.m_sharedRoot).entryList(
            QStringList() << QStringLiteral("file.txt.conflict-*"), QDir::Files);
        QCOMPARE(copies.size(), 1);
        QFile conflict(QDir(client.m_sharedRoot).filePath(copies.first()));
        QVERIFY(conflict.open(QIODevice::ReadOnly));
        QCOMPARE(conflict.readAll(), QByteArray("local edit"));
        QCOMPARE(network.independentBranches.size(), 1);
        QCOMPARE(network.independentBranches.constBegin().value(), QByteArray("local edit"));
    }

    void overflowedChangeQueueFallsBackToFullLocalScan()
    {
#ifdef Q_OS_LINUX
        QFile limitFile(QStringLiteral("/proc/sys/fs/inotify/max_queued_events"));
        if (!limitFile.open(QIODevice::ReadOnly))
            QSKIP("Cannot read the kernel inotify queue limit.");
        bool ok = false;
        const int limit = limitFile.readAll().trimmed().toInt(&ok);
        if (!ok || limit <= 0 || limit > 65536)
            QSKIP("The inotify queue limit is unsuitable for this test.");
        QTemporaryDir root;
        MockNetwork network;
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/a");
        network.etags.insert(url, "\"new\"");
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        const std::shared_ptr<SharedLocalMonitor> original = client.m_localMonitor;
        QVERIFY(original != nullptr);
        const QString a = QDir(client.m_sharedRoot).filePath(QStringLiteral("a"));
        const QString b = QDir(client.m_sharedRoot).filePath(QStringLiteral("b"));
        QFile file(a);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("new"), qint64(3));
        file.close();
        for (int i = 0; i < limit + 512; ++i) {
            QVERIFY(QFile::rename(a, b));
            QVERIFY(QFile::rename(b, a));
        }
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        QVERIFY(client.m_localMonitor != nullptr);
        QVERIFY(client.m_localMonitor.get() != original.get());
        QCOMPARE(network.uploadedBody, QByteArray("new"));
#endif
    }

    void hardLinkEditUpdatesAllSharedPaths()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString base = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"root"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/a</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/b</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        network.etags.insert(base + QStringLiteral("a"), "\"v2\"");
        network.etags.insert(base + QStringLiteral("b"), "\"v2\"");
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString a = QDir(client.m_sharedRoot).filePath(QStringLiteral("a"));
        const QString b = QDir(client.m_sharedRoot).filePath(QStringLiteral("b"));
        const QString external = QDir(root.path()).filePath(QStringLiteral("outside"));
        QFile file(a);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("old"), qint64(3));
        file.close();
        QCOMPARE(::link(QFile::encodeName(a).constData(), QFile::encodeName(b).constData()), 0);
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("a"), baseline);
        state.files.insert(QStringLiteral("b"), baseline);
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error));
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        const std::shared_ptr<SharedLocalMonitor> original = client.m_localMonitor;
        QVERIFY(original != nullptr);
        QCOMPARE(::link(QFile::encodeName(a).constData(),
                        QFile::encodeName(external).constData()), 0);
        QFile changed(external);
        QVERIFY(changed.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(changed.write("new"), qint64(3));
        changed.close();
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        QCOMPARE(client.m_localMonitor.get(), original.get());
        QStringList uploaded;
        for (int i = 0; i < network.operations.size(); ++i) {
            if (network.operations.at(i) == QNetworkAccessManager::PutOperation)
                uploaded.append(network.urls.at(i).path());
        }
        uploaded.sort();
        QCOMPARE(uploaded, QStringList({base + QStringLiteral("a"), base + QStringLiteral("b")}));
    }

    void backgroundTaskUsesRunningClientsChangeMonitor()
    {
        QTemporaryDir root;
        MockNetwork foregroundNetwork;
        foregroundNetwork.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"root"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        foregroundNetwork.etags.insert(url, "\"v2\"");
        const QString cache = QDir(root.path()).filePath(QStringLiteral("private"));
        const QString shared = QDir(root.path()).filePath(QStringLiteral("public"));
        const QString bridge = QDir(root.path()).filePath(QStringLiteral("ipc"));
        NextcloudClient foreground(nullptr, &foregroundNetwork);
        prepareSync(foreground, cache);
        foreground.m_sharedRoot = shared;
        foreground.m_syncBridgeDirectoryOverride = bridge;
        foreground.startForegroundSyncBridge();
        QVERIFY(foreground.m_syncBridgeServer.isListening());
        QVERIFY(QDir().mkpath(shared));
        QFile file(QDir(shared).filePath(QStringLiteral("file.txt")));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("old"), qint64(3));
        file.close();
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("file.txt"), baseline);
        QString error;
        QVERIFY(SharedState::save(QDir(cache).filePath(QStringLiteral("shared-state.json")),
                                  foreground.m_accountId, state, &error));
        foreground.previewSharedSync();
        QTRY_VERIFY(!foreground.m_sharedScanBusy && !foreground.m_sharedApplyPending);
        QVERIFY2(foreground.errorMessage().isEmpty(), qPrintable(foreground.errorMessage()));
        const std::shared_ptr<SharedLocalMonitor> original = foreground.m_localMonitor;
        QVERIFY(original != nullptr);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(file.write("updated"), qint64(7));
        file.close();
        const QString rootUrl = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        foregroundNetwork.heldPaths.insert(rootUrl);
        QProcess child;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("AUROOO_TEST_BRIDGE"), bridge);
        env.insert(QStringLiteral("AUROOO_TEST_CACHE"), cache);
        env.insert(QStringLiteral("AUROOO_TEST_SHARED"), shared);
        child.setProcessEnvironment(env);
        child.start(QCoreApplication::applicationFilePath(),
                    QStringList() << QStringLiteral("bridgeSubprocessWorker") << QStringLiteral("-silent"));
        QVERIFY(child.waitForStarted());
        QTRY_VERIFY(foregroundNetwork.heldReplies.contains(rootUrl));
        const quint64 requestId = foreground.m_requestId;
        foreground.browserLogin(QStringLiteral("https://cloud.example.test/nextcloud"));
        foreground.cancelBrowserLogin();
        QCOMPARE(foreground.m_requestId, requestId);
        foregroundNetwork.heldPaths.remove(rootUrl);
        foregroundNetwork.heldReplies.value(rootUrl)->complete();
        QTRY_VERIFY(child.state() == QProcess::NotRunning);
        QVERIFY2(child.exitStatus() == QProcess::NormalExit && child.exitCode() == 0,
                 child.readAllStandardOutput().constData());
        QCOMPARE(foreground.m_localMonitor.get(), original.get());
        QCOMPARE(foregroundNetwork.uploadedBody, QByteArray("updated"));
        QVERIFY(!foreground.m_isBackgroundSync);
    }

    void bridgeSubprocessWorker()
    {
        const QString bridge = QString::fromLocal8Bit(qgetenv("AUROOO_TEST_BRIDGE"));
        if (bridge.isEmpty())
            return;
        MockNetwork network;
        NextcloudClient background(nullptr, &network);
        prepareSync(background, QString::fromLocal8Bit(qgetenv("AUROOO_TEST_CACHE")));
        background.m_sharedRoot = QString::fromLocal8Bit(qgetenv("AUROOO_TEST_SHARED"));
        background.m_syncBridgeDirectoryOverride = bridge;
        background.m_isBackgroundSync = true;
        QSignalSpy finished(&background, &NextcloudClient::syncFinished);
        background.requestForegroundBackgroundSync();
        QTRY_COMPARE(finished.count(), 1);
        QVERIFY(finished.first().first().toBool());
        QVERIFY(network.urls.isEmpty());
    }

    void interruptedForegroundBridgeDoesNotStartConcurrentFallback()
    {
        QTemporaryDir root;
        const QString bridge = QDir(root.path()).filePath(QStringLiteral("ipc"));
        QVERIFY(QDir().mkdir(bridge));
        QVERIFY(QFile::setPermissions(bridge, QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                      | QFileDevice::ExeOwner));
        QLocalServer server;
        QVERIFY(server.listen(QDir(bridge).filePath(QStringLiteral("socket"))));
        connect(&server, &QLocalServer::newConnection, &server, [&server]() {
            QLocalSocket *peer = server.nextPendingConnection();
            QObject::connect(peer, &QLocalSocket::readyRead, peer, [peer]() {
                peer->readAll();
                peer->disconnectFromServer();
            });
        });
        MockNetwork network;
        NextcloudClient background(nullptr, &network);
        prepareSync(background, QDir(root.path()).filePath(QStringLiteral("private")));
        background.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        background.m_syncBridgeDirectoryOverride = bridge;
        background.m_isBackgroundSync = true;
        QSignalSpy finished(&background, &NextcloudClient::syncFinished);
        background.requestForegroundBackgroundSync();
        QTRY_COMPARE(finished.count(), 1);
        QVERIFY(!finished.first().first().toBool());
        QVERIFY(network.urls.isEmpty());
    }

    void foregroundBridgeRejectsDifferentAccountAndFallsBack()
    {
        QTemporaryDir root;
        const QString bridge = QDir(root.path()).filePath(QStringLiteral("ipc"));
        MockNetwork foregroundNetwork;
        MockNetwork backgroundNetwork;
        NextcloudClient foreground(nullptr, &foregroundNetwork);
        prepareSync(foreground, QDir(root.path()).filePath(QStringLiteral("fg")));
        foreground.m_syncBridgeDirectoryOverride = bridge;
        foreground.startForegroundSyncBridge();
        QVERIFY(foreground.m_syncBridgeServer.isListening());
        NextcloudClient background(nullptr, &backgroundNetwork);
        prepareSync(background, QDir(root.path()).filePath(QStringLiteral("bg")));
        background.m_accountId = QStringLiteral("different-account");
        background.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        background.m_syncBridgeDirectoryOverride = bridge;
        background.m_isBackgroundSync = true;
        QSignalSpy finished(&background, &NextcloudClient::syncFinished);
        background.requestForegroundBackgroundSync();
        QTRY_COMPARE(finished.count(), 1);
        QVERIFY(finished.first().first().toBool());
        QVERIFY(foregroundNetwork.urls.isEmpty());
        QVERIFY(!backgroundNetwork.urls.isEmpty());
    }

    void unresponsiveForegroundBridgeFallsBackAfterRequestExpires()
    {
        QTemporaryDir root;
        const QString bridge = QDir(root.path()).filePath(QStringLiteral("ipc"));
        QVERIFY(QDir().mkdir(bridge));
        QVERIFY(QFile::setPermissions(bridge, QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                      | QFileDevice::ExeOwner));
        QLocalServer server;
        QVERIFY(server.listen(QDir(bridge).filePath(QStringLiteral("socket"))));
        MockNetwork network;
        NextcloudClient background(nullptr, &network);
        prepareSync(background, QDir(root.path()).filePath(QStringLiteral("private")));
        background.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        background.m_syncBridgeDirectoryOverride = bridge;
        background.m_isBackgroundSync = true;
        QSignalSpy finished(&background, &NextcloudClient::syncFinished);
        background.requestForegroundBackgroundSync();
        QVERIFY(finished.wait(8000));
        QVERIFY(finished.first().first().toBool());
        QVERIFY(!network.urls.isEmpty());
    }

    void foregroundBridgeRejectsExpiredRequest()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient foreground(nullptr, &network);
        prepareSync(foreground, QDir(root.path()).filePath(QStringLiteral("private")));
        foreground.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        foreground.m_syncBridgeDirectoryOverride = QDir(root.path()).filePath(QStringLiteral("ipc"));
        foreground.startForegroundSyncBridge();
        foreground.previewSharedSync();
        QTRY_VERIFY(!foreground.m_sharedScanBusy && !foreground.m_sharedApplyPending);
        QVERIFY(foreground.m_localMonitor != nullptr);
        const int requestCount = network.urls.size();
        QLocalSocket socket;
        socket.connectToServer(QDir(foreground.m_syncBridgeDirectoryOverride)
                                   .filePath(QStringLiteral("socket")));
        QVERIFY(socket.waitForConnected());
        socket.write(foreground.m_accountId.toLatin1() + " 1\n");
        socket.flush();
        QSignalSpy response(&socket, &QLocalSocket::readyRead);
        QVERIFY(response.wait(3000));
        QCOMPARE(socket.readAll(), QByteArray("reject\n"));
        QVERIFY(!foreground.m_isBackgroundSync);
        QCOMPARE(network.urls.size(), requestCount);
    }

    void backgroundTimeoutKeepsUnfinishedState()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString base = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        network.heldPaths.insert(base);
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QSettings().setValue(client.accountSetting("offline/pins"), QVariantMap());
        client.m_isBackgroundSync = true;
        QSignalSpy finished(&client, &NextcloudClient::syncFinished);
        client.previewSharedSync();
        QTRY_VERIFY(network.heldReplies.contains(base));
        client.backgroundSyncTimedOut();
        QTRY_COMPARE(finished.count(), 1);
        QVERIFY(!finished.first().first().toBool());
        QVERIFY(!client.m_sharedScanBusy);
        QVERIFY(!client.m_sharedApplyLock);
        QVERIFY(!QSettings().value(client.accountSetting("shared/checkError")).toString().isEmpty());
    }

    void manualSyncKeepsActiveScan()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString base = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        network.heldPaths.insert(base);
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        client.previewSharedSync();
        QTRY_VERIFY(network.heldReplies.contains(base));
        const int requestCount = network.urls.size();
        client.syncNow();
        QVERIFY(client.m_sharedScanBusy);
        QCOMPARE(network.urls.size(), requestCount);
        QVERIFY(client.errorMessage().isEmpty());
        QCOMPARE(client.syncStatus(), QStringLiteral("Sync is already running."));
        network.heldPaths.remove(base);
        network.heldReplies.value(base)->complete();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
    }

    void manualSyncRecognizesSeparateBackgroundProcess()
    {
        QTemporaryDir root;
        const QString cache = QDir(root.path()).filePath(QStringLiteral("private"));
        const QString shared = QDir(root.path()).filePath(QStringLiteral("public"));
        const QString base = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        MockNetwork foregroundNetwork;
        MockNetwork backgroundNetwork;
        backgroundNetwork.heldPaths.insert(base);
        NextcloudClient foreground(nullptr, &foregroundNetwork);
        NextcloudClient background(nullptr, &backgroundNetwork);
        prepareSync(foreground, cache);
        prepareSync(background, cache);
        foreground.m_sharedRoot = shared;
        background.m_sharedRoot = shared;
        background.m_isBackgroundSync = true;
        background.startLocalBackgroundSync();
        QTRY_VERIFY(backgroundNetwork.heldReplies.contains(base));
        QVERIFY(QSettings().value(background.accountSetting(
            QStringLiteral("offline/syncInProgress"))).toBool());
        foreground.m_backgroundTaskState = RuntimeManager::Task::Running;
        foreground.refreshBackgroundActivity();
        QVERIFY(foreground.m_backgroundSyncing);
        foreground.syncNow();
        QVERIFY(foreground.errorMessage().isEmpty());
        QCOMPARE(foreground.syncStatus(), QStringLiteral("Sync is already running."));
        QVERIFY(foregroundNetwork.urls.isEmpty());
        background.backgroundSyncTimedOut();
        QVERIFY(!QSettings().value(background.accountSetting(
            QStringLiteral("offline/syncInProgress")), false).toBool());
        foreground.refreshBackgroundActivity();
        QVERIFY(!foreground.m_backgroundSyncing);
    }

    void busyBackgroundAttemptDoesNotReplaceExistingSyncStatus()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_isBackgroundSync = true;
        QLockFile lock(QDir(client.m_cacheRoot).filePath(QStringLiteral("sync.lock")));
        QVERIFY(lock.tryLock());
        const QString errorKey = client.accountSetting(QStringLiteral("shared/checkError"));
        QSettings().setValue(errorKey, QStringLiteral("previous error"));
        QSignalSpy finished(&client, &NextcloudClient::syncFinished);
        client.startLocalBackgroundSync();
        QCOMPARE(finished.count(), 1);
        QVERIFY(!finished.first().first().toBool());
        QCOMPARE(QSettings().value(errorKey).toString(), QStringLiteral("previous error"));
        QVERIFY(lock.isLocked());
        QVERIFY(network.urls.isEmpty());
    }

    void manualSyncContinuesDelegatedBackgroundScan()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString base = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        network.heldPaths.insert(base);
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        client.m_isBackgroundSync = true;
        client.m_delegatedBackgroundSync = true;
        client.startLocalBackgroundSync();
        QTRY_VERIFY(network.heldReplies.contains(base));
        QVERIFY(client.m_backgroundSyncDeadline.remainingTime() > 60000);
        const int requestCount = network.urls.size();
        client.syncNow();
        QVERIFY(client.m_sharedScanBusy);
        QVERIFY(!client.m_isBackgroundSync);
        QVERIFY(!client.m_delegatedBackgroundSync);
        QVERIFY(!client.m_backgroundSyncDeadline.isActive());
        QVERIFY(client.m_sharedApplyLock);
        QCOMPARE(network.urls.size(), requestCount);
        QVERIFY(client.errorMessage().isEmpty());
        network.heldPaths.remove(base);
        network.heldReplies.value(base)->complete();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY(!client.m_sharedApplyLock);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
    }

    void manualSyncTakesOverRealBridgeWithoutConcurrentFallback()
    {
        QTemporaryDir root;
        const QString cache = QDir(root.path()).filePath(QStringLiteral("private"));
        const QString shared = QDir(root.path()).filePath(QStringLiteral("public"));
        const QString bridge = QDir(root.path()).filePath(QStringLiteral("ipc"));
        const QString base = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        MockNetwork foregroundNetwork;
        MockNetwork backgroundNetwork;
        NextcloudClient foreground(nullptr, &foregroundNetwork);
        prepareSync(foreground, cache);
        foreground.m_sharedRoot = shared;
        foreground.m_syncBridgeDirectoryOverride = bridge;
        foreground.startForegroundSyncBridge();
        foreground.previewSharedSync();
        QTRY_VERIFY(!foreground.m_sharedScanBusy && !foreground.m_sharedApplyPending);
        QVERIFY(foreground.m_localMonitor != nullptr);
        foregroundNetwork.heldPaths.insert(base);

        NextcloudClient background(nullptr, &backgroundNetwork);
        prepareSync(background, cache);
        background.m_sharedRoot = shared;
        background.m_syncBridgeDirectoryOverride = bridge;
        background.m_isBackgroundSync = true;
        QSignalSpy finished(&background, &NextcloudClient::syncFinished);
        background.requestForegroundBackgroundSync();
        QTRY_VERIFY(foreground.m_delegatedBackgroundSync);
        QTRY_VERIFY(foregroundNetwork.heldReplies.contains(base));
        foreground.syncNow();
        QTRY_COMPARE(finished.count(), 1);
        QVERIFY(!finished.first().first().toBool());
        QVERIFY(backgroundNetwork.urls.isEmpty());
        QVERIFY(foreground.m_sharedScanBusy);
        QVERIFY(foreground.m_sharedApplyLock);
        QVERIFY(!foreground.m_backgroundSyncDeadline.isActive());
        foregroundNetwork.heldPaths.remove(base);
        foregroundNetwork.heldReplies.value(base)->complete();
        QTRY_VERIFY(!foreground.m_sharedScanBusy && !foreground.m_sharedApplyPending);
        QVERIFY(!foreground.m_sharedApplyLock);
        QVERIFY2(foreground.errorMessage().isEmpty(), qPrintable(foreground.errorMessage()));
    }

    void interruptedServerScanResumesOnlyWithUnchangedRoot_data()
    {
        QTest::addColumn<bool>("rootChanged");
        QTest::newRow("resume") << false;
        QTest::newRow("changed root requires fresh scan") << true;
    }

    void interruptedServerScanResumesOnlyWithUnchangedRoot()
    {
        QFETCH(bool, rootChanged);
        QTemporaryDir root;
        MockNetwork network;
        const QString base = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        const QByteArray rootEtag = rootChanged ? "\"new-root\"" : "\"old-root\"";
        const auto response = [](const QString &href, bool directory, const QByteArray &etag) {
            return QByteArray("<d:response><d:href>") + href.toUtf8()
                + "</d:href><d:propstat><d:prop><d:resourcetype>"
                + (directory ? QByteArray("<d:collection/>") : QByteArray())
                + "</d:resourcetype><d:getetag>" + etag
                + "</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status>"
                  "</d:propstat></d:response>";
        };
        const auto listing = [](const QByteArray &entries) {
            return QByteArray("<d:multistatus xmlns:d=\"DAV:\">") + entries
                + "</d:multistatus>";
        };
        network.listingBodies.insert(base, listing(
            response(base, true, rootEtag)
            + response(base + QStringLiteral("a/"), true, "\"a\"")
            + response(base + QStringLiteral("b/"), true, "\"b\"")));
        network.listingBodies.insert(base + QStringLiteral("a/"), listing(
            response(base + QStringLiteral("a/"), true, "\"a\"")
            + response(base + QStringLiteral("a/new.txt"), false, "\"new\"")));
        network.listingBodies.insert(base + QStringLiteral("b/"), listing(
            response(base + QStringLiteral("b/"), true, "\"b\"")
            + response(base + QStringLiteral("b/file.txt"), false, "\"bfile\"")));
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        SharedState::State state;
        state.remoteScanPending = true;
        state.scanRootEtag = "\"old-root\"";
        state.scanDirectories.insert(QStringLiteral("a"), SyncPlanner::Remote("\"a\""));
        state.scanDirectories.insert(QStringLiteral("b"), SyncPlanner::Remote("\"b\""));
        state.scanFiles.insert(QStringLiteral("a/old.txt"), SyncPlanner::Remote("\"old\""));
        state.scanVisitedDirectories.insert(QString());
        state.scanVisitedDirectories.insert(QStringLiteral("a"));
        state.scanPendingDirectories.append(QStringLiteral("b"));
        QString error;
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QVERIFY(SharedState::save(statePath, client.m_accountId, state, &error));
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        QCOMPARE(network.urls.contains(client.remoteUrl(QStringLiteral("a"), true)), rootChanged);
        QVERIFY(network.urls.contains(client.remoteUrl(QStringLiteral("b"), true)));
        QCOMPARE(QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("a/old.txt.aurooo"))),
                 !rootChanged);
        QCOMPARE(QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("a/new.txt.aurooo"))),
                 rootChanged);
        QVERIFY(QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("b/file.txt.aurooo"))));
        SharedState::State saved;
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &saved, &error), SharedState::Loaded);
        QVERIFY(saved.remoteIndexValid);
        QVERIFY(!saved.remoteScanPending);
    }

    void backgroundTimeoutPersistsServerScanCheckpoint()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString base = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        const QString folder = base + QStringLiteral("folder/");
        network.listingBodies.insert(base, R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"root"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"folder"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)");
        network.listingBodies.insert(folder, R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"folder"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"file"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)");
        network.heldPaths.insert(folder);
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QSettings().setValue(client.accountSetting("offline/pins"), QVariantMap());
        client.m_isBackgroundSync = true;
        QSignalSpy finished(&client, &NextcloudClient::syncFinished);
        client.previewSharedSync();
        QTRY_VERIFY(network.heldReplies.contains(folder));
        client.backgroundSyncTimedOut();
        QTRY_COMPARE(finished.count(), 1);
        SharedState::State checkpoint;
        QString error;
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &checkpoint, &error), SharedState::Loaded);
        QVERIFY(checkpoint.remoteScanPending);
        QVERIFY(!checkpoint.remoteIndexValid);
        QCOMPARE(checkpoint.scanPendingDirectories, QStringList{QStringLiteral("folder")});
        network.heldPaths.clear();
        network.heldReplies.clear();
        client.m_isBackgroundSync = false;
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        QVERIFY(QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("folder/file.txt.aurooo"))));
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &checkpoint, &error), SharedState::Loaded);
        QVERIFY(checkpoint.remoteIndexValid);
        QVERIFY(!checkpoint.remoteScanPending);
    }

    void changingServerDuringScanDoesNotCommitOrDelete()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString base = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        const QByteArray initial = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"first"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"folder"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        QByteArray changed = initial;
        changed.replace("\"first\"", "\"second\"");
        network.listingSequences.insert(base, QList<QByteArray>{initial, changed});
        network.listingBodies.insert(base + QStringLiteral("folder/"), R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"folder"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)");
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(QDir(client.m_sharedRoot).filePath(QStringLiteral("folder"))));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("folder/keep.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("keep"), qint64(4));
        local.close();
        SharedState::State state;
        state.directories.insert(QStringLiteral("folder"));
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("keep", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("folder/keep.txt"), baseline);
        QString error;
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QVERIFY(SharedState::save(statePath, client.m_accountId, state, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy);
        QVERIFY(!client.errorMessage().isEmpty());
        QCOMPARE(review.count(), 0);
        QVERIFY(QFileInfo::exists(local.fileName()));
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &state, &error), SharedState::Loaded);
        QVERIFY(!state.remoteIndexValid);
        QVERIFY(state.files.contains(QStringLiteral("folder/keep.txt")));
    }

    void everyServerScanRechecksRootVersion()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString base = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        const QByteArray first = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"root1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"dir1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        const QByteArray folder = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"dir1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        network.listingBodies.insert(base, first);
        network.listingBodies.insert(base + QStringLiteral("folder/"), folder);
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        QByteArray second = first;
        second.replace("\"root1\"", "\"root2\"");
        second.replace("\"dir1\"", "\"dir2\"");
        QByteArray third = second;
        third.replace("\"root2\"", "\"root3\"");
        QByteArray updatedFolder = folder;
        updatedFolder.replace("\"dir1\"", "\"dir2\"");
        network.listingSequences.insert(base, QList<QByteArray>{second, third});
        network.listingBodies[base + QStringLiteral("folder/")] = updatedFolder;
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY(!client.errorMessage().isEmpty());
        SharedState::State saved;
        QString error;
        QCOMPARE(SharedState::load(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                   client.m_accountId, &saved, &error), SharedState::Loaded);
        QCOMPARE(saved.remoteRootEtag, QByteArray("\"root1\""));
    }

    void checkpointRetainsCompletedFoldersAcrossTimeout()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString base = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        const QByteArray start = "<d:multistatus xmlns:d=\"DAV:\">";
        const QByteArray end = "</d:multistatus>";
        const auto directory = [](const QString &href, const QByteArray &tag) {
            return QByteArray("<d:response><d:href>") + href.toUtf8()
                + "</d:href><d:propstat><d:prop><d:resourcetype><d:collection/>"
                  "</d:resourcetype><d:getetag>" + tag
                + "</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status>"
                  "</d:propstat></d:response>";
        };
        QByteArray listing = start + directory(base, "\"root\"");
        for (int i = 0; i < 18; ++i) {
            const QString name = QStringLiteral("dir%1").arg(i, 2, 10, QLatin1Char('0'));
            const QString path = base + name + QLatin1Char('/');
            listing += directory(path, "\"folder\"");
            network.listingBodies.insert(path, start + directory(path, "\"folder\"") + end);
        }
        network.listingBodies.insert(base, listing + end);
        const QString blocked = base + QStringLiteral("dir17/");
        network.heldPaths.insert(blocked);
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        client.m_isBackgroundSync = true;
        QSignalSpy finished(&client, &NextcloudClient::syncFinished);
        client.previewSharedSync();
        QTRY_VERIFY(network.heldReplies.contains(blocked));
        client.backgroundSyncTimedOut();
        QTRY_COMPARE(finished.count(), 1);
        SharedState::State checkpoint;
        QString error;
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &checkpoint, &error), SharedState::Loaded);
        QVERIFY(checkpoint.remoteScanPending);
        QCOMPARE(checkpoint.scanPendingDirectories,
                 (QStringList{QStringLiteral("dir16"), QStringLiteral("dir17")}));
        network.urls.clear();
        network.heldPaths.clear();
        network.heldReplies.clear();
        client.m_isBackgroundSync = false;
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        for (int i = 0; i < 18; ++i) {
            const QString name = QStringLiteral("dir%1").arg(i, 2, 10, QLatin1Char('0'));
            QCOMPARE(network.urls.contains(client.remoteUrl(name, true)), i >= 16);
        }
    }

    void sharedAdditionCreatesAndUpdatesPlaceholder()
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
        const QString placeholder = QDir(client.m_sharedRoot).filePath(QStringLiteral("new.txt.aurooo"));
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QCOMPARE(review.count(), 0);
        QVERIFY(QFileInfo::exists(placeholder));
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
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QCOMPARE(review.count(), 0);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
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
        QTRY_COMPARE(opened.size(), 1);
        QCOMPARE(review.count(), 0);
        QCOMPARE(opened.first().toLocalFile(), QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt")));
        QFile result(opened.first().toLocalFile());
        QVERIFY(result.open(QIODevice::ReadOnly));
        QCOMPARE(result.readAll(), QByteArray("content"));
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    }

    void openingFileDownloadsWhileScanIsRunning()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString rootUrl = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        const QString fileUrl = rootUrl + QStringLiteral("file.txt");
        network.heldPaths.insert(rootUrl);
        network.downloads.insert(fileUrl, QByteArray("content"));
        network.etags.insert(fileUrl, QByteArray("\"v1\""));
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        client.previewSharedSync();
        QTRY_VERIFY(network.heldReplies.contains(rootUrl));
        QVERIFY(client.m_sharedScanBusy);
        client.m_activeDownloads.insert(QStringLiteral("file.txt"));
        QDesktopServices::setUrlHandler(QStringLiteral("file"), this, "open");
        client.openFile(QStringLiteral("file.txt"), QStringLiteral("file.txt"));
        QCOMPARE(network.urls.last().path(), fileUrl);
        QTRY_COMPARE(opened.size(), 1);
        QVERIFY(client.m_sharedScanBusy);
        QVERIFY(client.m_activeDownloads.contains(QStringLiteral("file.txt")));
        const QString openedPath = opened.first().toLocalFile();
        QVERIFY(openedPath.startsWith(root.path() + QStringLiteral("/.AuroOo-open-")));
        QCOMPARE(QFileInfo(openedPath).fileName(), QStringLiteral("file.txt"));
        QFile openedFile(openedPath);
        QVERIFY(openedFile.open(QIODevice::ReadOnly));
        QCOMPARE(openedFile.readAll(), QByteArray("content"));
        QVERIFY(!QFileInfo::exists(QDir(client.m_sharedRoot).filePath("file.txt")));
        QVERIFY(client.sessionNotice().isEmpty());
        QCOMPARE(QDir(QDir(client.m_cacheRoot).filePath(QStringLiteral("independent-copies")))
                     .entryList(QStringList() << QStringLiteral("*.json"), QDir::Files | QDir::Hidden).size(), 1);
        client.m_activeDownloads.remove(QStringLiteral("file.txt"));
        network.heldPaths.remove(rootUrl);
        network.heldReplies.value(rootUrl)->complete();
        const QString publicPath = QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt"));
        QTRY_VERIFY(QFileInfo::exists(publicPath));
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QFile publicFile(publicPath);
        QVERIFY(publicFile.open(QIODevice::ReadOnly));
        QCOMPARE(publicFile.readAll(), QByteArray("content"));
        publicFile.close();
        QVERIFY(!QFileInfo::exists(publicPath + QStringLiteral(".aurooo")));
        QCOMPARE(opened.size(), 1);
        const QDir records(QDir(client.m_cacheRoot).filePath(QStringLiteral("independent-copies")));
        const QStringList names = records.entryList(QStringList() << QStringLiteral("*.json"),
                                                     QDir::Files | QDir::Hidden);
        QFile record(records.filePath(names.first()));
        QVERIFY(record.open(QIODevice::ReadOnly));
        QVERIFY(!QJsonDocument::fromJson(record.readAll()).object()
                     .value(QStringLiteral("materialize")).toBool(true));
        record.close();
        QTRY_VERIFY(!client.m_openMaterializeRequested && !client.m_sharedScanBusy
                    && !client.m_sharedApplyPending);
        QVERIFY(QFile::remove(publicPath));
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY(!QFileInfo::exists(publicPath));
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    }

    void openedFilePublicationWaitsForExternalLock()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString fileUrl = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.downloads.insert(fileUrl, QByteArray("content"));
        network.etags.insert(fileUrl, QByteArray("\"v1\""));
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString copyDirectory = QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-test"));
        QVERIFY(QDir().mkpath(copyDirectory));
        QFile copy(QDir(copyDirectory).filePath(QStringLiteral("file.txt")));
        QVERIFY(copy.open(QIODevice::WriteOnly));
        QCOMPARE(copy.write("content"), qint64(7));
        copy.close();
        QString error;
        QVERIFY2(rememberCopy(client, QStringLiteral("file.txt"), copyDirectory,
                              QByteArray("\"v1\""), &error), qPrintable(error));
        QLockFile lock(QDir(client.m_cacheRoot).filePath(QStringLiteral("sync.lock")));
        QVERIFY(lock.tryLock());
        client.m_openMaterializeRequested = true;
        QVERIFY(QMetaObject::invokeMethod(&client.m_openMaterializeTimer, "timeout"));
        QVERIFY(client.m_openMaterializeTimer.isActive());
        QVERIFY(!client.m_sharedScanBusy);
        QVERIFY(client.errorMessage().isEmpty());
        lock.unlock();
        const QString publicPath = QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt"));
        QTRY_VERIFY(QFileInfo::exists(publicPath));
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
    }

    void openedFilePublicationRefreshesUnchangedCopyWhenServerChanged()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString fileUrl = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.downloads.insert(fileUrl, QByteArray("server"));
        network.etags.insert(fileUrl, QByteArray("\"v2\""));
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v2"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString copyDirectory = QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-test"));
        QVERIFY(QDir().mkpath(copyDirectory));
        QFile copy(QDir(copyDirectory).filePath(QStringLiteral("file.txt")));
        QVERIFY(copy.open(QIODevice::WriteOnly));
        QCOMPARE(copy.write("original"), qint64(8));
        copy.close();
        QString error;
        QVERIFY2(rememberCopy(client, QStringLiteral("file.txt"), copyDirectory,
                              QByteArray("\"v1\""), &error), qPrintable(error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        client.previewSharedSync();
        const QString publicPath = QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt"));
        QTRY_VERIFY(QFileInfo::exists(publicPath));
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        QCOMPARE(review.count(), 0);
        QVERIFY(copy.open(QIODevice::ReadOnly));
        QCOMPARE(copy.readAll(), QByteArray("server"));
        QFile published(publicPath);
        QVERIFY(published.open(QIODevice::ReadOnly));
        QCOMPARE(published.readAll(), QByteArray("server"));
    }

    void openedFilePublicationSurvivesClientRestart()
    {
        QTemporaryDir root;
        const QString privateRoot = QDir(root.path()).filePath(QStringLiteral("private"));
        const QString publicRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        const QString copyDirectory = QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-test"));
        QVERIFY(QDir().mkpath(publicRoot));
        QVERIFY(QDir().mkpath(copyDirectory));
        QFile copy(QDir(copyDirectory).filePath(QStringLiteral("file.txt")));
        QVERIFY(copy.open(QIODevice::WriteOnly));
        QCOMPARE(copy.write("content"), qint64(7));
        copy.close();
        {
            NextcloudClient client;
            prepareSync(client, privateRoot);
            client.m_sharedRoot = publicRoot;
            QString error;
            QVERIFY2(rememberCopy(client, QStringLiteral("file.txt"), copyDirectory,
                                  QByteArray("\"v1\""), &error), qPrintable(error));
        }
        MockNetwork network;
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.downloads.insert(url, QByteArray("content"));
        network.etags.insert(url, QByteArray("\"v1\""));
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        NextcloudClient restarted(nullptr, &network);
        prepareSync(restarted, privateRoot);
        restarted.m_sharedRoot = publicRoot;
        restarted.previewSharedSync();
        const QString publicPath = QDir(publicRoot).filePath(QStringLiteral("file.txt"));
        QTRY_VERIFY(QFileInfo::exists(publicPath));
        QTRY_VERIFY(!restarted.m_sharedScanBusy && !restarted.m_sharedApplyPending);
        QFile published(publicPath);
        QVERIFY(published.open(QIODevice::ReadOnly));
        QCOMPARE(published.readAll(), QByteArray("content"));
    }

    void repeatedOpenReusesEditedCopyDuringSync()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.downloads.insert(url, "original");
        network.etags.insert(url, "\"v1\"");
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        client.m_sharedScanBusy = true;
        QDesktopServices::setUrlHandler(QStringLiteral("file"), this, "open");
        client.openFile(QStringLiteral("file.txt"), QStringLiteral("file.txt"));
        QTRY_COMPARE(opened.size(), 1);
        const QString copyPath = opened.first().toLocalFile();
        QFile copy(copyPath);
        QVERIFY(copy.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(copy.write("edited"), qint64(6));
        copy.close();
        const int requestCount = network.urls.size();
        client.openFile(QStringLiteral("file.txt"), QStringLiteral("file.txt"));
        QCOMPARE(opened.size(), 2);
        QCOMPARE(opened.last().toLocalFile(), copyPath);
        QCOMPARE(network.urls.size(), requestCount);
        QVERIFY(copy.open(QIODevice::ReadOnly));
        QCOMPARE(copy.readAll(), QByteArray("edited"));
        const QDir records(QDir(client.m_cacheRoot).filePath(QStringLiteral("independent-copies")));
        QCOMPARE(records.entryList(QStringList() << QStringLiteral("*.json"),
                                  QDir::Files | QDir::Hidden).size(), 1);
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    }

    void simultaneousOpenDoesNotCreateAnotherCopy()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.downloads.insert(url, "content");
        network.heldPaths.insert(url);
        const QString cache = QDir(root.path()).filePath(QStringLiteral("private"));
        const QString shared = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(shared));
        NextcloudClient first(nullptr, &network);
        NextcloudClient second(nullptr, &network);
        prepareSync(first, cache);
        prepareSync(second, cache);
        first.m_sharedRoot = shared;
        second.m_sharedRoot = shared;
        first.m_sharedScanBusy = true;
        second.m_sharedScanBusy = true;
        QDesktopServices::setUrlHandler(QStringLiteral("file"), this, "open");
        first.openFile(QStringLiteral("file.txt"), QStringLiteral("file.txt"));
        QVERIFY(network.heldReplies.contains(url));
        second.openFile(QStringLiteral("file.txt"), QStringLiteral("file.txt"));
        QVERIFY(!second.errorMessage().isEmpty());
        QCOMPARE(network.urls.size(), 1);
        network.heldPaths.remove(url);
        network.heldReplies.value(url)->complete();
        QTRY_COMPARE(opened.size(), 1);
        second.openFile(QStringLiteral("file.txt"), QStringLiteral("file.txt"));
        QCOMPARE(opened.size(), 2);
        QCOMPARE(opened.first(), opened.last());
        QCOMPARE(network.urls.size(), 1);
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    }

    void differentFilesCanOpenAtTheSameTime()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString rootUrl = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        const QString firstUrl = rootUrl + QStringLiteral("one/file.txt");
        const QString secondUrl = rootUrl + QStringLiteral("two/file.txt");
        network.downloads.insert(firstUrl, "one");
        network.downloads.insert(secondUrl, "two");
        network.heldPaths.insert(firstUrl);
        network.heldPaths.insert(secondUrl);
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        client.m_sharedScanBusy = true;
        QDesktopServices::setUrlHandler(QStringLiteral("file"), this, "open");
        client.openFile(QStringLiteral("one/file.txt"), QStringLiteral("file.txt"));
        client.openFile(QStringLiteral("two/file.txt"), QStringLiteral("file.txt"));
        QCOMPARE(network.urls.size(), 2);
        QVERIFY(network.heldReplies.contains(firstUrl));
        QVERIFY(network.heldReplies.contains(secondUrl));
        network.heldReplies.value(firstUrl)->complete();
        network.heldReplies.value(secondUrl)->complete();
        QTRY_COMPARE(opened.size(), 2);
        QVERIFY(opened.first() != opened.last());
        const QSet<QUrl> firstOpen{opened.first(), opened.last()};
        client.openFile(QStringLiteral("one/file.txt"), QStringLiteral("file.txt"));
        client.openFile(QStringLiteral("two/file.txt"), QStringLiteral("file.txt"));
        QCOMPARE(opened.size(), 4);
        QCOMPARE(QSet<QUrl>({opened.at(2), opened.at(3)}), firstOpen);
        QCOMPARE(network.urls.size(), 2);
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    }

    void repeatedOpenReusesCopyAfterRestartOffline()
    {
        QTemporaryDir root;
        const QString cache = QDir(root.path()).filePath(QStringLiteral("private"));
        const QString shared = QDir(root.path()).filePath(QStringLiteral("public"));
        const QString directory = QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-test"));
        QVERIFY(QDir().mkpath(shared));
        QVERIFY(QDir().mkpath(directory));
        QFile copy(QDir(directory).filePath(QStringLiteral("file.txt")));
        QVERIFY(copy.open(QIODevice::WriteOnly));
        QCOMPARE(copy.write("original"), qint64(8));
        copy.close();
        {
            NextcloudClient first;
            prepareSync(first, cache);
            first.m_sharedRoot = shared;
            QString error;
            QVERIFY(rememberCopy(first, QStringLiteral("file.txt"), directory, "\"v1\"", &error));
        }
        QVERIFY(copy.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(copy.write("edited"), qint64(6));
        copy.close();
        MockNetwork network;
        NextcloudClient restarted(nullptr, &network);
        prepareSync(restarted, cache);
        restarted.m_sharedRoot = shared;
        restarted.setRestoreOffline(true);
        QDesktopServices::setUrlHandler(QStringLiteral("file"), this, "open");
        restarted.openFile(QStringLiteral("file.txt"), QStringLiteral("file.txt"));
        QCOMPARE(opened.size(), 1);
        QCOMPARE(opened.first().toLocalFile(), copy.fileName());
        QVERIFY(network.urls.isEmpty());
        QVERIFY(copy.open(QIODevice::ReadOnly));
        QCOMPARE(copy.readAll(), QByteArray("edited"));
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    }

    void repeatedOpenReusesSharedFileDuringSync()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("content"), qint64(7));
        local.close();
        SharedState::State state;
        SyncPlanner::Baseline base;
        base.materialized = true;
        base.etag = "\"v1\"";
        base.hash = QCryptographicHash::hash("content", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("file.txt"), base);
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                 client.m_accountId, state, &error));
        QDesktopServices::setUrlHandler(QStringLiteral("file"), this, "open");
        client.openFile(QStringLiteral("file.txt"), QStringLiteral("file.txt"));
        client.m_sharedScanBusy = true;
        client.openFile(QStringLiteral("file.txt"), QStringLiteral("file.txt"));
        QCOMPARE(opened.size(), 2);
        QCOMPARE(opened.first(), opened.last());
        QCOMPARE(opened.first().toLocalFile(), local.fileName());
        QVERIFY(network.urls.isEmpty());
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    }

    void placeholderReusesOpenedCopyWhileSyncing_data()
    {
        QTest::addColumn<bool>("offline");
        QTest::newRow("online") << false;
        QTest::newRow("offline") << true;
    }

    void placeholderReusesOpenedCopyWhileSyncing()
    {
        QFETCH(bool, offline);
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString directory = QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-test"));
        QVERIFY(QDir().mkpath(directory));
        QFile copy(QDir(directory).filePath(QStringLiteral("file.txt")));
        QVERIFY(copy.open(QIODevice::WriteOnly));
        QCOMPARE(copy.write("content"), qint64(7));
        copy.close();
        QString error;
        QVERIFY(rememberCopy(client, QStringLiteral("file.txt"), directory, "\"v1\"", &error));
        QByteArray hash;
        QVERIFY(SharedSnapshot::createPlaceholder(client.m_sharedRoot, client.m_accountId,
                    QStringLiteral("file.txt"), client.m_cacheRoot, &hash, &error));
        client.m_sharedScanBusy = true;
        client.setRestoreOffline(offline);
        QDesktopServices::setUrlHandler(QStringLiteral("file"), this, "open");
        client.requestOpenUri(QUrl::fromLocalFile(
            QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt.aurooo"))));
        QCOMPARE(opened.size(), 1);
        QCOMPARE(opened.first().toLocalFile(), copy.fileName());
        QVERIFY(client.m_pendingOpenUri.isEmpty());
        QVERIFY(network.urls.isEmpty());
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    }

    void missingOrUnsafeOpenedCopyIsNotRecreated_data()
    {
        QTest::addColumn<bool>("symlink");
        QTest::newRow("missing") << false;
        QTest::newRow("symlink") << true;
    }

    void missingOrUnsafeOpenedCopyIsNotRecreated()
    {
        QFETCH(bool, symlink);
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString directory = QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-test"));
        QVERIFY(QDir().mkpath(directory));
        const QString copyPath = QDir(directory).filePath(QStringLiteral("file.txt"));
        QFile copy(copyPath);
        QVERIFY(copy.open(QIODevice::WriteOnly));
        QCOMPARE(copy.write("original"), qint64(8));
        copy.close();
        QString error;
        QVERIFY(rememberCopy(client, QStringLiteral("file.txt"), directory, "\"v1\"", &error));
        QVERIFY(copy.remove());
        QFile external(QDir(root.path()).filePath(QStringLiteral("external")));
        QVERIFY(external.open(QIODevice::WriteOnly));
        QCOMPARE(external.write("external"), qint64(8));
        external.close();
        if (symlink)
            QVERIFY(QFile::link(external.fileName(), copyPath));
        client.m_sharedScanBusy = true;
        client.openFile(QStringLiteral("file.txt"), QStringLiteral("file.txt"));
        QVERIFY(!client.errorMessage().isEmpty());
        QVERIFY(opened.isEmpty());
        QVERIFY(network.urls.isEmpty());
        QVERIFY(external.open(QIODevice::ReadOnly));
        QCOMPARE(external.readAll(), QByteArray("external"));
    }

    void legacyOpenedCopiesAreNotDiscarded()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        for (const QString &name : {QStringLiteral("one"), QStringLiteral("two")}) {
            const QString directory = QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-") + name);
            QVERIFY(QDir().mkpath(directory));
            QFile copy(QDir(directory).filePath(QStringLiteral("file.txt")));
            QVERIFY(copy.open(QIODevice::WriteOnly));
            QCOMPARE(copy.write(name.toUtf8()), qint64(3));
            copy.close();
            QString error;
            QVERIFY(rememberCopy(client, QStringLiteral("file.txt"), directory, "\"v1\"", &error));
        }
        client.openFile(QStringLiteral("file.txt"), QStringLiteral("file.txt"));
        QVERIFY(!client.errorMessage().isEmpty());
        QVERIFY(opened.isEmpty());
        QVERIFY(network.urls.isEmpty());
        for (const QString &name : {QStringLiteral("one"), QStringLiteral("two")}) {
            QFile copy(QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-") + name
                                                   + QStringLiteral("/file.txt")));
            QVERIFY(copy.open(QIODevice::ReadOnly));
            QCOMPARE(copy.readAll(), name.toUtf8());
        }
    }

    void independentOpenSurvivesSyncCancellation()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString fileUrl = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.downloads.insert(fileUrl, QByteArray("content"));
        network.heldPaths.insert(fileUrl);
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        client.m_sharedScanBusy = true;
        QDesktopServices::setUrlHandler(QStringLiteral("file"), this, "open");
        client.openFile(QStringLiteral("file.txt"), QStringLiteral("file.txt"));
        QVERIFY(network.heldReplies.contains(fileUrl));
        ++client.m_requestId;
        network.heldReplies.value(fileUrl)->complete();
        QTRY_COMPARE(opened.size(), 1);
        QVERIFY(client.m_sharedScanBusy);
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    }

    void independentCopyUploadsOnlyWhenServerVersionIsUnchanged_data()
    {
        QTest::addColumn<QByteArray>("remoteEtag");
        QTest::addColumn<bool>("upload");
        QTest::newRow("unchanged server") << QByteArray("\"v1\"") << true;
        QTest::newRow("changed server") << QByteArray("\"v2\"") << false;
        QTest::newRow("missing server version") << QByteArray() << false;
        QTest::newRow("weak server version") << QByteArray("W/\"v1\"") << false;
    }

    void independentCopyUploadsOnlyWhenServerVersionIsUnchanged()
    {
        QFETCH(QByteArray, remoteEtag);
        QFETCH(bool, upload);
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.etags.insert(url, QByteArray("\"v3\""));
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString directory = QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-test"));
        QVERIFY(QDir().mkpath(directory));
        QFile copy(QDir(directory).filePath(QStringLiteral("file.txt")));
        QVERIFY(copy.open(QIODevice::WriteOnly));
        QCOMPARE(copy.write("original"), qint64(8));
        copy.close();
        QString error;
        QVERIFY2(rememberCopy(client, QStringLiteral("file.txt"), directory,
                                                 QByteArray("\"v1\""), &error), qPrintable(error));
        QVERIFY(copy.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(copy.write("edited"), qint64(6));
        copy.close();
        client.m_sharedScanBusy = true;
        client.m_independentCopiesProcessed = true;
        client.m_sharedRemoteFiles.insert(QStringLiteral("file.txt"), SyncPlanner::Remote(remoteEtag));
        client.startIndependentCopySync();
        if (upload) {
            QTRY_COMPARE(network.uploadedBody, QByteArray("edited"));
            const int uploadIndex = network.operations.indexOf(QNetworkAccessManager::PutOperation);
            QVERIFY(uploadIndex >= 0);
            QCOMPARE(network.matchConditions.at(uploadIndex), QByteArray("\"v1\""));
            QTRY_VERIFY(!client.m_sharedScanBusy);
        } else {
            QTRY_VERIFY(!client.m_sharedScanBusy);
            QVERIFY(network.uploadedBody.isEmpty());
            QVERIFY(client.m_independentCopyConflicts.contains(QStringLiteral("file.txt")));
        }
        QVERIFY(copy.open(QIODevice::ReadOnly));
        QCOMPARE(copy.readAll(), QByteArray("edited"));
    }

    void unchangedOpenedCopyRefreshesFromServer_data()
    {
        QTest::addColumn<bool>("concurrentEdit");
        QTest::addColumn<bool>("downloadFailure");
        QTest::addColumn<bool>("branch");
        QTest::newRow("server changed") << false << false << false;
        QTest::newRow("edited during download") << true << false << false;
        QTest::newRow("download failed") << false << true << false;
        QTest::newRow("separate server branch") << false << false << true;
    }

    void unchangedOpenedCopyRefreshesFromServer()
    {
        QFETCH(bool, concurrentEdit);
        QFETCH(bool, downloadFailure);
        QFETCH(bool, branch);
        QTemporaryDir root;
        MockNetwork network;
        const QString remotePath = branch ? QStringLiteral("file.conflict.txt") : QStringLiteral("file.txt");
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/") + remotePath;
        network.etags.insert(url, QByteArray("\"v2\""));
        network.downloads.insert(url, QByteArray("server change"));
        if (concurrentEdit)
            network.heldPaths.insert(url);
        if (downloadFailure)
            network.failedDownloads.insert(url);
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString directory = QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-test"));
        QVERIFY(QDir().mkpath(directory));
        QFile copy(QDir(directory).filePath(QStringLiteral("file.txt")));
        QVERIFY(copy.open(QIODevice::WriteOnly));
        QCOMPARE(copy.write("original"), qint64(8));
        copy.close();
        QString error;
        QVERIFY(rememberCopy(client, QStringLiteral("file.txt"), directory, "\"v1\"", &error));
        const QString recordPath = QDir(client.m_cacheRoot).filePath(
            QStringLiteral("independent-copies/.AuroOo-open-test.json"));
        if (branch) {
            QFile record(recordPath);
            QVERIFY(record.open(QIODevice::ReadOnly));
            QJsonObject data = QJsonDocument::fromJson(record.readAll()).object();
            record.close();
            data.insert(QStringLiteral("remotePath"), remotePath);
            QVERIFY(record.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QVERIFY(record.write(QJsonDocument(data).toJson(QJsonDocument::Compact)) > 0);
            record.close();
        }
        client.m_sharedScanBusy = true;
        client.m_independentCopiesProcessed = true;
        client.m_sharedRemoteFiles.insert(remotePath, SyncPlanner::Remote("\"v2\""));
        client.startIndependentCopySync();
        if (concurrentEdit) {
            QTRY_VERIFY(network.heldReplies.contains(url));
            QVERIFY(copy.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QCOMPARE(copy.write("local edit"), qint64(10));
            copy.close();
            network.heldReplies.value(url)->complete();
        }
        QTRY_VERIFY(!client.m_sharedScanBusy);
        QVERIFY(copy.open(QIODevice::ReadOnly));
        QCOMPARE(copy.readAll(), concurrentEdit ? QByteArray("local edit")
                    : downloadFailure ? QByteArray("original") : QByteArray("server change"));
        QVERIFY(network.matchConditions.contains(QByteArray("\"v2\"")));
        QVERIFY(!network.operations.contains(QNetworkAccessManager::PutOperation));
        if (concurrentEdit)
            QVERIFY(client.m_independentCopyConflicts.contains(QStringLiteral("file.txt")));
        if (downloadFailure)
            QVERIFY(!client.errorMessage().isEmpty());
        QFile record(recordPath);
        QVERIFY(record.open(QIODevice::ReadOnly));
        const QJsonObject data = QJsonDocument::fromJson(record.readAll()).object();
        QCOMPARE(data.value(QStringLiteral("etag")).toString(),
                 concurrentEdit || downloadFailure ? QStringLiteral("\"v1\"") : QStringLiteral("\"v2\""));
    }

    void simultaneousOpenedCopyAndServerChangesRequireConfirmation()
    {
        QTemporaryDir root;
        MockNetwork network;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v2"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString directory = QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-test"));
        QVERIFY(QDir().mkpath(directory));
        QFile copy(QDir(directory).filePath(QStringLiteral("file.txt")));
        QVERIFY(copy.open(QIODevice::WriteOnly));
        QCOMPARE(copy.write("original"), qint64(8));
        copy.close();
        QString error;
        QVERIFY(rememberCopy(client, QStringLiteral("file.txt"), directory, "\"v1\"", &error));
        QVERIFY(copy.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(copy.write("edited"), qint64(6));
        copy.close();
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        bool conflict = false;
        for (const QVariant &entry : client.sharedSyncChanges()) {
            const QVariantMap item = entry.toMap();
            if (item.value(QStringLiteral("path")).toString() == QStringLiteral("file.txt")
                && item.value(QStringLiteral("action")).toString() == QStringLiteral("conflict"))
                conflict = true;
        }
        QVERIFY(conflict);
        QVERIFY(!network.operations.contains(QNetworkAccessManager::PutOperation));
        QVERIFY(copy.open(QIODevice::ReadOnly));
        QCOMPARE(copy.readAll(), QByteArray("edited"));
    }

    void independentCopyKeepsConcurrentEditsForNextSync()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.etags.insert(url, QByteArray("\"v2\""));
        network.heldPaths.insert(url);
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString directory = QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-test"));
        QVERIFY(QDir().mkpath(directory));
        QFile copy(QDir(directory).filePath(QStringLiteral("file.txt")));
        QVERIFY(copy.open(QIODevice::WriteOnly));
        QCOMPARE(copy.write("original"), qint64(8));
        copy.close();
        QString error;
        QVERIFY(rememberCopy(client, QStringLiteral("file.txt"), directory,
                                               QByteArray("\"v1\""), &error));
        QVERIFY(copy.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(copy.write("first edit"), qint64(10));
        copy.close();
        client.m_sharedScanBusy = true;
        client.m_independentCopiesProcessed = true;
        client.m_sharedBase.remoteIndexValid = true;
        client.m_sharedBase.remoteRootEtag = "\"old-root\"";
        client.m_sharedRemoteFiles.insert(QStringLiteral("file.txt"), SyncPlanner::Remote("\"v1\""));
        client.startIndependentCopySync();
        QTRY_VERIFY(network.heldReplies.contains(url));
        SharedState::State saved;
        QCOMPARE(SharedState::load(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                   client.m_accountId, &saved, &error), SharedState::Loaded);
        QVERIFY(!saved.remoteIndexValid);
        QCOMPARE(network.uploadedBody, QByteArray("first edit"));
        QVERIFY(copy.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(copy.write("second edit"), qint64(11));
        copy.close();
        network.heldReplies.value(url)->complete();
        QTRY_VERIFY(!client.m_sharedScanBusy);
        QFile record(QDir(client.m_cacheRoot).filePath(
            QStringLiteral("independent-copies/.AuroOo-open-test.json")));
        QVERIFY(record.open(QIODevice::ReadOnly));
        const QJsonObject data = QJsonDocument::fromJson(record.readAll()).object();
        QCOMPARE(data.value(QStringLiteral("etag")).toString(), QStringLiteral("\"v2\""));
        QCOMPARE(data.value(QStringLiteral("hash")).toString().toLatin1(),
                 QCryptographicHash::hash("first edit", QCryptographicHash::Sha256).toHex());
        QVERIFY(copy.open(QIODevice::ReadOnly));
        QCOMPARE(copy.readAll(), QByteArray("second edit"));
    }

    void independentCopyPreconditionFailureKeepsEdits()
    {
        QTemporaryDir root;
        MockNetwork network;
        network.uploadStatus = 412;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString directory = QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-test"));
        QVERIFY(QDir().mkpath(directory));
        QFile copy(QDir(directory).filePath(QStringLiteral("file.txt")));
        QVERIFY(copy.open(QIODevice::WriteOnly));
        QCOMPARE(copy.write("original"), qint64(8));
        copy.close();
        QString error;
        QVERIFY(rememberCopy(client, QStringLiteral("file.txt"), directory,
                                               QByteArray("\"v1\""), &error));
        QVERIFY(copy.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(copy.write("edited"), qint64(6));
        copy.close();
        client.m_sharedScanBusy = true;
        client.m_independentCopiesProcessed = true;
        client.m_sharedRemoteFiles.insert(QStringLiteral("file.txt"), SyncPlanner::Remote("\"v1\""));
        client.startIndependentCopySync();
        QTRY_VERIFY(!client.m_sharedScanBusy);
        QVERIFY(client.errorMessage().contains(QStringLiteral("412")));
        QVERIFY(copy.open(QIODevice::ReadOnly));
        QCOMPARE(copy.readAll(), QByteArray("edited"));
        QFile record(QDir(client.m_cacheRoot).filePath(
            QStringLiteral("independent-copies/.AuroOo-open-test.json")));
        QVERIFY(record.open(QIODevice::ReadOnly));
        QCOMPARE(QJsonDocument::fromJson(record.readAll()).object().value(QStringLiteral("etag")).toString(),
                 QStringLiteral("\"v1\""));
    }

    void logoutDuringIndependentCopyUploadPreservesState()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.heldPaths.insert(url);
        network.etags.insert(url, QByteArray("\"v2\""));
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString directory = QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-test"));
        QVERIFY(QDir().mkpath(directory));
        QFile copy(QDir(directory).filePath(QStringLiteral("file.txt")));
        QVERIFY(copy.open(QIODevice::WriteOnly));
        QCOMPARE(copy.write("original"), qint64(8));
        copy.close();
        QString error;
        QVERIFY(rememberCopy(client, QStringLiteral("file.txt"), directory,
                             QByteArray("\"v1\""), &error));
        QVERIFY(copy.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(copy.write("edited"), qint64(6));
        copy.close();
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        const QString recordPath = QDir(client.m_cacheRoot).filePath(
            QStringLiteral("independent-copies/.AuroOo-open-test.json"));
        const QString account = client.m_accountId;
        client.m_sharedScanBusy = true;
        client.m_independentCopiesProcessed = true;
        client.m_sharedRemoteFiles.insert(QStringLiteral("file.txt"), SyncPlanner::Remote("\"v1\""));
        client.startIndependentCopySync();
        QTRY_VERIFY(network.heldReplies.contains(url));
        client.logout();
        QVERIFY(!client.m_sharedScanBusy);
        QFile record(recordPath);
        QVERIFY(record.open(QIODevice::ReadOnly));
        QCOMPARE(QJsonDocument::fromJson(record.readAll()).object().value(QStringLiteral("etag")).toString(),
                 QStringLiteral("\"v1\""));
        SharedState::State saved;
        QCOMPARE(SharedState::load(statePath, account, &saved, &error),
                 SharedState::Loaded);
        QVERIFY(!saved.remoteIndexValid);
        QVERIFY(copy.open(QIODevice::ReadOnly));
        QCOMPARE(copy.readAll(), QByteArray("edited"));
    }

    void normalSyncUploadsEditedIndependentCopy()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.etags.insert(url, QByteArray("\"v2\""));
        network.downloads.insert(url, QByteArray("edited"));
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString directory = QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-test"));
        QVERIFY(QDir().mkpath(directory));
        QFile copy(QDir(directory).filePath(QStringLiteral("file.txt")));
        QVERIFY(copy.open(QIODevice::WriteOnly));
        QCOMPARE(copy.write("original"), qint64(8));
        copy.close();
        QString error;
        QVERIFY(rememberCopy(client, QStringLiteral("file.txt"), directory, "\"v1\"", &error));
        QVERIFY(copy.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(copy.write("edited"), qint64(6));
        copy.close();
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        QCOMPARE(network.uploadedBody, QByteArray("edited"));
        QVERIFY(network.matchConditions.contains(QByteArray("\"v1\"")));
    }

    void multipleCopiesUploadOnlyWithoutCompetingEdits_data()
    {
        QTest::addColumn<bool>("editBoth");
        QTest::newRow("one edited") << false;
        QTest::newRow("both edited") << true;
    }

    void multipleCopiesUploadOnlyWithoutCompetingEdits()
    {
        QFETCH(bool, editBoth);
        QTemporaryDir root;
        MockNetwork network;
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.etags.insert(url, QByteArray("\"v2\""));
        network.downloads.insert(url, QByteArray("one"));
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        for (const QString &suffix : {QStringLiteral("one"), QStringLiteral("two")}) {
            const QString directory = QDir(root.path()).filePath(
                QStringLiteral(".AuroOo-open-") + suffix);
            QVERIFY(QDir().mkpath(directory));
            QFile copy(QDir(directory).filePath(QStringLiteral("file.txt")));
            QVERIFY(copy.open(QIODevice::WriteOnly));
            QCOMPARE(copy.write("original"), qint64(8));
            copy.close();
            QString error;
            QVERIFY(rememberCopy(client, QStringLiteral("file.txt"), directory,
                                                   "\"v1\"", &error));
            if (editBoth || suffix == QStringLiteral("one")) {
                QVERIFY(copy.open(QIODevice::WriteOnly | QIODevice::Truncate));
                QVERIFY(copy.write(suffix.toUtf8()) > 0);
            }
        }
        client.m_sharedScanBusy = true;
        client.m_independentCopiesProcessed = true;
        client.m_sharedRemoteFiles.insert(QStringLiteral("file.txt"), SyncPlanner::Remote("\"v1\""));
        client.startIndependentCopySync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        if (editBoth) {
            QVERIFY(network.uploadedBody.isEmpty());
            QVERIFY(client.m_independentCopyConflicts.contains(QStringLiteral("file.txt")));
            QCOMPARE(client.m_independentCopyLocations.value(QStringLiteral("file.txt")).size(), 2);
            const QVariantMap conflict = client.sharedSyncChanges().first().toMap();
            QCOMPARE(conflict.value(QStringLiteral("action")).toString(), QStringLiteral("conflict"));
            QCOMPARE(conflict.value(QStringLiteral("copyLocations")).toStringList().size(), 2);
        } else {
            QCOMPARE(network.uploadedBody, QByteArray("one"));
            QVERIFY(client.m_independentCopyConflicts.isEmpty());
        }
    }

    void independentBranchesPreserveVersionsAndRetry_data()
    {
        QTest::addColumn<bool>("lostResponse");
        QTest::addColumn<bool>("failedVerification");
        QTest::addColumn<bool>("concurrentEdit");
        QTest::addColumn<bool>("foreignContent");
        QTest::addColumn<bool>("mainChanged");
        QTest::newRow("normal") << false << false << false << false << false;
        QTest::newRow("lost PUT reply") << true << false << false << false << false;
        QTest::newRow("retry after uncertain PUT") << true << true << false << false << false;
        QTest::newRow("edit during upload") << false << false << true << false << false;
        QTest::newRow("remote branch changed") << false << false << false << true << false;
        QTest::newRow("main and server changed") << false << false << false << false << true;
    }

    void independentBranchesPreserveVersionsAndRetry()
    {
        QFETCH(bool, lostResponse);
        QFETCH(bool, failedVerification);
        QFETCH(bool, concurrentEdit);
        QFETCH(bool, foreignContent);
        QFETCH(bool, mainChanged);
        QTemporaryDir root;
        MockNetwork network;
        network.storeIndependentBranches = true;
        network.loseIndependentBranchResponse = lostResponse;
        network.failIndependentBranchVerification = failedVerification;
        network.holdIndependentBranch = concurrentEdit;
        network.changeIndependentBranchContent = foreignContent;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString path = QStringLiteral("file.txt");
        const QByteArray baseHash = QCryptographicHash::hash("server", QCryptographicHash::Sha256).toHex();
        const QByteArray localHash = QCryptographicHash::hash(
            mainChanged ? QByteArray("main-edit") : QByteArray("server"), QCryptographicHash::Sha256).toHex();
        QFile main(QDir(client.m_sharedRoot).filePath(path));
        QVERIFY(main.open(QIODevice::WriteOnly));
        QCOMPARE(main.write(mainChanged ? QByteArray("main-edit") : QByteArray("server")),
                 mainChanged ? qint64(9) : qint64(6));
        main.close();
        SyncPlanner::Baseline base;
        base.materialized = true;
        base.etag = "\"v2\"";
        base.hash = baseHash;
        if (mainChanged) {
            base.etag = "\"v1\"";
            network.downloads.insert(QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt"), "server");
            network.etags.insert(QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt"), "\"v2\"");
        }
        client.m_sharedBase.files.insert(path, base);
        client.m_sharedRemoteFiles.insert(path, SyncPlanner::Remote("\"v2\""));
        SyncPlanner::Local local;
        local.kind = SyncPlanner::File;
        local.hash = localHash;
        client.m_sharedLocalFiles.insert(path, local);
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                 client.m_accountId, client.m_sharedBase, &error));
        QStringList recordPaths;
        for (const QString &version : {QStringLiteral("one"), QStringLiteral("two")}) {
            const QString folder = QStringLiteral(".AuroOo-open-") + version;
            const QString directory = QDir(root.path()).filePath(folder);
            QVERIFY(QDir().mkpath(directory));
            QFile copy(QDir(directory).filePath(path));
            QVERIFY(copy.open(QIODevice::WriteOnly));
            QCOMPARE(copy.write("original"), qint64(8));
            copy.close();
            QVERIFY(rememberCopy(client, path, directory, "\"v1\"", &error));
            QVERIFY(copy.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QCOMPARE(copy.write(version.toUtf8()), qint64(3));
            copy.close();
            recordPaths.append(QDir(client.m_cacheRoot).filePath(
                QStringLiteral("independent-copies/") + folder + QStringLiteral(".json")));
        }
        const auto confirm = [&]() {
            client.m_independentCopyConflicts.insert(path);
            client.m_sharedPlan = {SyncPlanner::Change{path, SyncPlanner::Conflict, QByteArray(), baseHash}};
            client.m_sharedReviewFingerprint = client.sharedSnapshotFingerprint();
            client.confirmSharedSync();
        };
        confirm();
        if (concurrentEdit) {
            QTRY_VERIFY(!network.heldReplies.isEmpty());
            QFile copy(QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-one/file.txt")));
            QVERIFY(copy.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QCOMPARE(copy.write("during"), qint64(6));
            copy.close();
            network.holdIndependentBranch = false;
            network.heldReplies.constBegin().value()->complete();
        }
        QTRY_VERIFY(!client.m_sharedApplyPending);
        if (foreignContent) {
            QVERIFY(!client.errorMessage().isEmpty());
            QCOMPARE(network.independentBranches.size(), 1);
            QFile record(recordPaths.first());
            QVERIFY(record.open(QIODevice::ReadOnly));
            QVERIFY(QJsonDocument::fromJson(record.readAll()).object().contains(QStringLiteral("branchPending")));
            record.close();
            confirm();
            QTRY_VERIFY(!client.m_sharedApplyPending);
            QCOMPARE(network.independentBranches.size(), 1);
            QCOMPARE(network.downloads.value(network.independentBranches.keys().first()), QByteArray("foreign"));
            return;
        }
        if (failedVerification) {
            QVERIFY(!client.errorMessage().isEmpty());
            QCOMPARE(network.independentBranches.size(), 1);
            QFile record(recordPaths.first());
            QVERIFY(record.open(QIODevice::ReadOnly));
            QVERIFY(QJsonDocument::fromJson(record.readAll()).object().contains(QStringLiteral("branchPending")));
            record.close();
            network.failIndependentBranchVerification = false;
            client.setErrorMessage(QString());
            confirm();
            QTRY_VERIFY(!client.m_sharedApplyPending);
        }
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        QCOMPARE(network.independentBranches.size(), mainChanged ? 3 : 2);
        QVERIFY(network.independentBranches.values().contains("one"));
        QVERIFY(network.independentBranches.values().contains("two"));
        if (mainChanged) {
            const QString conflict = path + QStringLiteral(".conflict-")
                + QString::fromLatin1(localHash.left(12)) + QStringLiteral(".txt");
            QFile saved(QDir(client.m_sharedRoot).filePath(conflict));
            QVERIFY(saved.open(QIODevice::ReadOnly));
            QCOMPARE(saved.readAll(), QByteArray("main-edit"));
            const QString remoteConflict =
                QStringLiteral("/nextcloud/remote.php/dav/files/alice/") + conflict;
            QCOMPARE(network.independentBranches.value(remoteConflict), QByteArray("main-edit"));
            QVERIFY(client.m_sharedBase.files.contains(conflict));
            client.m_sharedLocalFiles[path].hash = baseHash;
        }
        if (concurrentEdit) {
            QFile copy(QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-one/file.txt")));
            QVERIFY(copy.open(QIODevice::ReadOnly));
            QCOMPARE(copy.readAll(), QByteArray("during"));
            copy.close();
            confirm();
            QTRY_VERIFY(!client.m_sharedApplyPending);
            QVERIFY(network.independentBranches.values().contains("during"));
        }
        for (const QString &recordPath : recordPaths) {
            QFile record(recordPath);
            QVERIFY(record.open(QIODevice::ReadOnly));
            const QJsonObject data = QJsonDocument::fromJson(record.readAll()).object();
            QCOMPARE(data.value(QStringLiteral("path")).toString(), path);
            QVERIFY(!data.contains(QStringLiteral("branchPending")));
            QVERIFY(!data.value(QStringLiteral("remotePath")).toString().isEmpty());
        }
        QFile copy(QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-one/file.txt")));
        QVERIFY(copy.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(copy.write("later"), qint64(5));
        copy.close();
        confirm();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QCOMPARE(network.independentBranches.size(), concurrentEdit || mainChanged ? 4 : 3);
        QVERIFY(network.independentBranches.values().contains("later"));
        QVERIFY(network.independentBranches.values().contains("one"));
        QVERIFY(main.open(QIODevice::ReadOnly));
        QCOMPARE(main.readAll(), QByteArray("server"));
        for (int i = 0; i < network.operations.size(); ++i) {
            if (network.operations.at(i) == QNetworkAccessManager::PutOperation) {
                QCOMPARE(network.conditions.at(i), QByteArray("*"));
                QVERIFY(network.matchConditions.at(i).isEmpty());
                QVERIFY(network.urls.at(i).path().contains(QStringLiteral(".conflict-")));
            }
        }
    }

    void independentBranchKeepsMaterializationRequest_data()
    {
        QTest::addColumn<bool>("edited");
        QTest::addColumn<bool>("noBaseline");
        QTest::addColumn<bool>("noServer");
        QTest::addColumn<bool>("missingLocal");
        QTest::newRow("unchanged opened placeholder") << false << false << false << false;
        QTest::newRow("published branch and placeholder") << true << false << false << false;
        QTest::newRow("opened without shared baseline") << false << true << false << false;
        QTest::newRow("branch without shared baseline") << true << true << false << false;
        QTest::newRow("missing placeholder with changed server") << true << false << false << true;
    }

    void independentBranchKeepsMaterializationRequest()
    {
        QFETCH(bool, edited);
        QFETCH(bool, noBaseline);
        QFETCH(bool, noServer);
        QFETCH(bool, missingLocal);
        QTemporaryDir root;
        MockNetwork network;
        network.storeIndependentBranches = true;
        const QString path = QStringLiteral("file.txt");
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.downloads.insert(url, "server");
        network.etags.insert(url, "\"v2\"");
        network.failedDownloads.insert(url);
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QString error;
        if (!noBaseline) {
            SyncPlanner::Baseline base;
            base.etag = "\"v1\"";
            QVERIFY(SharedSnapshot::createPlaceholder(client.m_sharedRoot, client.m_accountId,
                                                       path, client.m_cacheRoot, &base.hash, &error));
            client.m_sharedBase.files.insert(path, base);
            SyncPlanner::Local local;
            local.kind = SyncPlanner::Placeholder;
            local.hash = base.hash;
            client.m_sharedLocalFiles.insert(path, local);
            if (missingLocal)
                QVERIFY(QFile::remove(QDir(client.m_sharedRoot).filePath(path + QStringLiteral(".aurooo"))));
        }
        if (!noServer)
            client.m_sharedRemoteFiles.insert(path, SyncPlanner::Remote("\"v2\""));
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                 client.m_accountId, client.m_sharedBase, &error));
        const QString folder = QStringLiteral(".AuroOo-open-materialize");
        const QString directory = QDir(root.path()).filePath(folder);
        QVERIFY(QDir().mkpath(directory));
        QFile copy(QDir(directory).filePath(path));
        QVERIFY(copy.open(QIODevice::WriteOnly));
        QCOMPARE(copy.write("opened"), qint64(6));
        copy.close();
        QVERIFY(rememberCopy(client, path, directory, "\"v1\"", &error));
        if (edited) {
            QVERIFY(copy.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QCOMPARE(copy.write("edited"), qint64(6));
            copy.close();
        }
        const QString recordPath = QDir(client.m_cacheRoot).filePath(
            QStringLiteral("independent-copies/") + folder + QStringLiteral(".json"));
        const auto confirm = [&]() {
            QVERIFY(SharedSnapshot::scan(client.m_sharedRoot, client.m_accountId,
                                         &client.m_sharedLocalFiles, &client.m_sharedLocalDirectories, &error));
            client.m_independentCopyConflicts.insert(path);
            client.m_sharedPlan = {SyncPlanner::Change{path, SyncPlanner::Conflict, QByteArray(), QByteArray()}};
            client.m_sharedReviewFingerprint = client.sharedSnapshotFingerprint();
            client.confirmSharedSync();
        };
        confirm();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QVERIFY(!client.errorMessage().isEmpty());
        QFile record(recordPath);
        QVERIFY(record.open(QIODevice::ReadOnly));
        QJsonObject data = QJsonDocument::fromJson(record.readAll()).object();
        record.close();
        QVERIFY(data.value(QStringLiteral("materialize")).toBool());
        QVERIFY(client.m_independentCopyMaterializations.value(path).contains(recordPath));
        QCOMPARE(network.independentBranches.size(), edited ? 1 : 0);
        if (edited)
            QVERIFY(!data.value(QStringLiteral("remotePath")).toString().isEmpty());
        QVERIFY(!QFileInfo::exists(QDir(client.m_sharedRoot).filePath(path)));
        network.failedDownloads.clear();
        client.m_sharedRemoteFiles.insert(path, SyncPlanner::Remote("\"v2\""));
        client.setErrorMessage(QString());
        confirm();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        QVERIFY(record.open(QIODevice::ReadOnly));
        data = QJsonDocument::fromJson(record.readAll()).object();
        QVERIFY(!data.value(QStringLiteral("materialize")).toBool());
        QVERIFY(!client.m_independentCopyMaterializations.contains(path));
        QFile main(QDir(client.m_sharedRoot).filePath(path));
        QVERIFY(main.open(QIODevice::ReadOnly));
        QCOMPARE(main.readAll(), QByteArray("server"));
        QVERIFY(copy.open(QIODevice::ReadOnly));
        QCOMPARE(copy.readAll(), edited ? QByteArray("edited") : QByteArray("opened"));
        QCOMPARE(network.independentBranches.size(), edited ? 1 : 0);
    }

    void deletedServerFileIsRestoredFromOpenedCopy_data()
    {
        QTest::addColumn<bool>("hadBaseline");
        QTest::addColumn<bool>("serverReappeared");
        QTest::newRow("no baseline") << false << false;
        QTest::newRow("deleted on both sides") << true << false;
        QTest::newRow("server changed during apply") << false << true;
    }

    void deletedServerFileRestoresOnlyAfterReview_data()
    {
        QTest::addColumn<bool>("multipleCopies");
        QTest::addColumn<bool>("differentCopies");
        QTest::newRow("one copy") << false << false;
        QTest::newRow("identical legacy copies") << true << false;
        QTest::newRow("different legacy copies") << true << true;
    }

    void deletedServerFileRestoresOnlyAfterReview()
    {
        QFETCH(bool, multipleCopies);
        QFETCH(bool, differentCopies);
        QTemporaryDir root;
        MockNetwork network;
        const QString path = QStringLiteral("file.txt");
        network.etags.insert(QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt"),
                             QByteArray("\"restored\""));
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString directory = QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-test"));
        QVERIFY(QDir().mkpath(directory));
        QFile copy(QDir(directory).filePath(path));
        QVERIFY(copy.open(QIODevice::WriteOnly));
        QCOMPARE(copy.write("opened"), qint64(6));
        copy.close();
        QString error;
        QVERIFY(rememberCopy(client, path, directory, "\"old\"", &error));
        if (multipleCopies) {
            const QString secondDirectory = QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-other"));
            QVERIFY(QDir().mkpath(secondDirectory));
            QFile second(QDir(secondDirectory).filePath(path));
            QVERIFY(second.open(QIODevice::WriteOnly));
            QCOMPARE(second.write(differentCopies ? QByteArray("different") : QByteArray("opened")),
                     differentCopies ? qint64(9) : qint64(6));
            second.close();
            QVERIFY(rememberCopy(client, path, secondDirectory, "\"old\"", &error));
        }
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        bool warning = false;
        for (const QVariant &entry : client.sharedSyncChanges()) {
            const QVariantMap change = entry.toMap();
            if (change.value(QStringLiteral("path")).toString() == path)
                warning = change.value(QStringLiteral("restoreMissingOpenedFile")).toBool();
        }
        QVERIFY(warning);
        QVERIFY(!network.operations.contains(QNetworkAccessManager::PutOperation));
        QVERIFY(!QFileInfo::exists(QDir(client.m_sharedRoot).filePath(path)));
        client.confirmSharedSync();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        if (differentCopies) {
            QCOMPARE(applied.count(), 0);
            QVERIFY(!client.errorMessage().isEmpty());
            QVERIFY(!network.operations.contains(QNetworkAccessManager::PutOperation));
            QVERIFY(!QFileInfo::exists(QDir(client.m_sharedRoot).filePath(path)));
            return;
        }
        QCOMPARE(applied.count(), 1);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        QCOMPARE(network.uploadedBody, QByteArray("opened"));
        QVERIFY(network.conditions.contains(QByteArray("*")));
        QFile restored(QDir(client.m_sharedRoot).filePath(path));
        QVERIFY(restored.open(QIODevice::ReadOnly));
        QCOMPARE(restored.readAll(), QByteArray("opened"));
    }

    void deletedServerFileIsRestoredFromOpenedCopy()
    {
        QFETCH(bool, hadBaseline);
        QFETCH(bool, serverReappeared);
        QTemporaryDir root;
        MockNetwork network;
        network.uploadStatus = serverReappeared ? 412 : 201;
        network.etags.insert(QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt"),
                             QByteArray("\"restored\""));
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString path = QStringLiteral("file.txt");
        const QString directory = QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-test"));
        QVERIFY(QDir().mkpath(directory));
        QFile copy(QDir(directory).filePath(path));
        QVERIFY(copy.open(QIODevice::WriteOnly));
        QCOMPARE(copy.write("opened"), qint64(6));
        copy.close();
        QString error;
        QVERIFY(rememberCopy(client, path, directory, "\"old\"", &error));
        if (hadBaseline) {
            SyncPlanner::Baseline base;
            base.materialized = true;
            base.etag = "\"old\"";
            base.hash = QCryptographicHash::hash("previous", QCryptographicHash::Sha256).toHex();
            client.m_sharedBase.files.insert(path, base);
        }
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                 client.m_accountId, client.m_sharedBase, &error));
        client.m_independentCopyConflicts.insert(path);
        const QString recordPath = QDir(client.m_cacheRoot).filePath(
            QStringLiteral("independent-copies/.AuroOo-open-test.json"));
        client.m_independentCopyMaterializations[path].append(recordPath);
        client.m_sharedPlan = {SyncPlanner::Change{path, SyncPlanner::Conflict, QByteArray(), QByteArray()}};
        client.m_sharedReviewFingerprint = client.sharedSnapshotFingerprint();
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.confirmSharedSync();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QCOMPARE(applied.count(), serverReappeared ? 0 : 1);
        QCOMPARE(network.uploadedBody, QByteArray("opened"));
        QVERIFY(network.conditions.contains(QByteArray("*")));
        QFile main(QDir(client.m_sharedRoot).filePath(path));
        QVERIFY(main.open(QIODevice::ReadOnly));
        QCOMPARE(main.readAll(), QByteArray("opened"));
        QVERIFY(copy.open(QIODevice::ReadOnly));
        QCOMPARE(copy.readAll(), QByteArray("opened"));
        QFile record(recordPath);
        QVERIFY(record.open(QIODevice::ReadOnly));
        const QJsonObject data = QJsonDocument::fromJson(record.readAll()).object();
        QCOMPARE(data.value(QStringLiteral("materialize")).toBool(), serverReappeared);
        if (serverReappeared)
            QVERIFY(!client.errorMessage().isEmpty());
        else
            QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
    }

    void fileFolderConflictsKeepBothAfterOneConfirmation_data()
    {
        QTest::addColumn<bool>("remoteFolder");
        QTest::addColumn<bool>("hadBaseline");
        QTest::newRow("remote folder, new local file") << true << false;
        QTest::newRow("remote folder, existing local file") << true << true;
        QTest::newRow("remote file, new local folder") << false << false;
        QTest::newRow("remote file, existing local folder") << false << true;
    }

    void fileFolderConflictsKeepBothAfterOneConfirmation()
    {
        QFETCH(bool, remoteFolder);
        QFETCH(bool, hadBaseline);
        QTemporaryDir root;
        MockNetwork network;
        network.storeIndependentBranches = true;
        const QString rootUrl = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        const QByteArray self = R"(<d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>)";
        const QByteArray item = remoteFolder
            ? R"(<d:response><d:href>/nextcloud/remote.php/dav/files/alice/item/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"folder"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>)"
            : R"(<d:response><d:href>/nextcloud/remote.php/dav/files/alice/item</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"server"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>)";
        network.listingBodies.insert(rootUrl,
            QByteArray(R"(<d:multistatus xmlns:d="DAV:">)") + self + item + "</d:multistatus>");
        if (remoteFolder) {
            network.listingBodies.insert(rootUrl + QStringLiteral("item/"),
                R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/item/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"folder"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/item/server.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"child"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)");
        }
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        if (!remoteFolder)
            QVERIFY(QDir().mkpath(QDir(client.m_sharedRoot).filePath(QStringLiteral("item/sub"))));
        QFile local(QDir(client.m_sharedRoot).filePath(
            remoteFolder ? QStringLiteral("item") : QStringLiteral("item/sub/local.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("local contents"), qint64(14));
        local.close();
        SharedState::State state;
        if (hadBaseline && !remoteFolder) {
            SyncPlanner::Baseline base;
            base.materialized = true;
            base.etag = "\"server\"";
            base.hash = QCryptographicHash::hash("previous", QCryptographicHash::Sha256).toHex();
            state.files.insert(QStringLiteral("item"), base);
        } else if (hadBaseline) {
            state.directories.insert(QStringLiteral("item"));
        }
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                 client.m_accountId, state, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_VERIFY2(review.count() == 1, qPrintable(client.errorMessage()));
        client.confirmSharedSync();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        QCOMPARE(applied.count(), 1);
        const QStringList copies = QDir(client.m_sharedRoot).entryList(
            QStringList() << QStringLiteral("item.conflict-*"),
            QDir::AllEntries | QDir::NoDotAndDotDot);
        QCOMPARE(copies.size(), 1);
        const QString branch = copies.first();
        QFile saved(QDir(client.m_sharedRoot).filePath(
            branch + (remoteFolder ? QString() : QStringLiteral("/sub/local.txt"))));
        QVERIFY(saved.open(QIODevice::ReadOnly));
        QCOMPARE(saved.readAll(), QByteArray("local contents"));
        QCOMPARE(network.independentBranches.value(rootUrl + branch
            + (remoteFolder ? QString() : QStringLiteral("/sub/local.txt"))),
            QByteArray("local contents"));
        if (remoteFolder) {
            QVERIFY(QFileInfo(QDir(client.m_sharedRoot).filePath(QStringLiteral("item"))).isDir());
            QVERIFY(QFileInfo::exists(QDir(client.m_sharedRoot).filePath(
                QStringLiteral("item/server.txt.aurooo"))));
        } else {
            QVERIFY(QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("item.aurooo"))));
        }
    }

    void fileFolderConflictsAreAppliedTogether()
    {
        QTemporaryDir root;
        MockNetwork network;
        network.storeIndependentBranches = true;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(QDir(client.m_sharedRoot).filePath(QStringLiteral("two"))));
        QFile one(QDir(client.m_sharedRoot).filePath(QStringLiteral("one")));
        QVERIFY(one.open(QIODevice::WriteOnly));
        QCOMPARE(one.write("first"), qint64(5));
        one.close();
        QFile two(QDir(client.m_sharedRoot).filePath(QStringLiteral("two/child")));
        QVERIFY(two.open(QIODevice::WriteOnly));
        QCOMPARE(two.write("second"), qint64(6));
        two.close();
        QString error;
        QVERIFY(SharedSnapshot::scan(client.m_sharedRoot, client.m_accountId,
            &client.m_sharedLocalFiles, &client.m_sharedLocalDirectories, &error));
        client.m_sharedRemoteDirectories.insert(QStringLiteral("one"), SyncPlanner::Remote("\"folder\""));
        client.m_sharedRemoteFiles.insert(QStringLiteral("two"), SyncPlanner::Remote("\"file\""));
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                 client.m_accountId, client.m_sharedBase, &error));
        client.m_sharedPlan = {
            SyncPlanner::Change{QStringLiteral("one"), SyncPlanner::Conflict, QByteArray(), QByteArray()},
            SyncPlanner::Change{QStringLiteral("two"), SyncPlanner::Conflict, QByteArray(), QByteArray()},
            SyncPlanner::Change{QStringLiteral("two/child"), SyncPlanner::Conflict, QByteArray(), QByteArray()}};
        client.m_sharedPinRevision = QSettings().value(
            client.accountSetting(QStringLiteral("offline/pinRevision")), 0).toULongLong();
        client.m_sharedReviewFingerprint = client.sharedSnapshotFingerprint();
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.confirmSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        QCOMPARE(network.independentBranches.size(), 2);
        QVERIFY(network.independentBranches.values().contains("first"));
        QVERIFY(network.independentBranches.values().contains("second"));
        QVERIFY(QFileInfo(QDir(client.m_sharedRoot).filePath(QStringLiteral("one"))).isDir());
        QVERIFY(QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("two.aurooo"))));
    }

    void typeConflictKeepsSafeStateAfterInterruptedApply()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(QDir(client.m_sharedRoot).filePath(QStringLiteral("item"))));
        QFile child(QDir(client.m_sharedRoot).filePath(QStringLiteral("item/child")));
        QVERIFY(child.open(QIODevice::WriteOnly));
        QCOMPARE(child.write("local"), qint64(5));
        child.close();
        QString error;
        QVERIFY(SharedSnapshot::scan(client.m_sharedRoot, client.m_accountId,
            &client.m_sharedLocalFiles, &client.m_sharedLocalDirectories, &error));
        client.m_sharedRemoteFiles.insert(QStringLiteral("item"), SyncPlanner::Remote("\"server\""));
        SyncPlanner::Baseline base;
        base.materialized = true;
        base.etag = "\"server\"";
        base.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        client.m_sharedBase.files.insert(QStringLiteral("item"), base);
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QVERIFY(SharedState::save(statePath, client.m_accountId, client.m_sharedBase, &error));
        client.m_sharedPlan = {
            SyncPlanner::Change{QStringLiteral("item"), SyncPlanner::Conflict, QByteArray(), QByteArray()},
            SyncPlanner::Change{QStringLiteral("item/child"), SyncPlanner::Conflict, QByteArray(), QByteArray()}};
        QVERIFY2(client.resolveSharedTypeConflicts(QStringList{QStringLiteral("item")}, &error),
                 qPrintable(error));
        SharedState::State restored;
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &restored, &error), SharedState::Loaded);
        QVERIFY(!restored.files.contains(QStringLiteral("item")));
        QMap<QString, SyncPlanner::Local> local;
        QSet<QString> directories;
        QVERIFY(SharedSnapshot::scan(client.m_sharedRoot, client.m_accountId,
                                     &local, &directories, &error));
        const QVector<SyncPlanner::Change> plan = SyncPlanner::compare(
            restored.files, client.m_sharedRemoteFiles, local);
        bool serverPreserved = false;
        bool localPreserved = false;
        for (const SyncPlanner::Change &change : plan) {
            QVERIFY(change.action != SyncPlanner::DeleteRemote);
            QVERIFY(change.action != SyncPlanner::DeleteLocal);
            serverPreserved = serverPreserved || (change.path == QStringLiteral("item")
                && change.action == SyncPlanner::CreatePlaceholder);
            localPreserved = localPreserved || (change.path.startsWith(QStringLiteral("item.conflict-"))
                && change.action == SyncPlanner::Upload);
        }
        QVERIFY(serverPreserved);
        QVERIFY(localPreserved);
    }

    void placeholderFolderIsReplacedAfterConfirmation()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString rootUrl = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        network.listingBodies.insert(rootUrl,
            R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/item</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"server"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)");
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(QDir(client.m_sharedRoot).filePath(QStringLiteral("item/sub"))));
        QString error;
        QByteArray hash;
        QVERIFY(SharedSnapshot::createPlaceholder(client.m_sharedRoot, client.m_accountId,
            QStringLiteral("item/sub/cloud.txt"), client.m_cacheRoot, &hash, &error));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("item/sub/local.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("local contents"), qint64(14));
        local.close();
        SharedState::State state;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                 client.m_accountId, state, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        QVERIFY(QFileInfo::exists(local.fileName()));
        QVERIFY(!QFileInfo::exists(QDir(root.path()).filePath(QStringLiteral(".AuroOo-recovery"))));
        bool warned = false;
        for (const QVariant &entry : client.sharedSyncChanges()) {
            const QVariantMap item = entry.toMap();
            if (item.value(QStringLiteral("path")).toString() == QStringLiteral("item"))
                warned = item.value(QStringLiteral("replaceLocalFolder")).toBool();
        }
        QVERIFY(warned);
        client.confirmSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        QVERIFY(!QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("item"))));
        QVERIFY(QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("item.aurooo"))));
        const QDir recovery(QDir(root.path()).filePath(QStringLiteral(".AuroOo-recovery")));
        const QStringList copies = recovery.entryList(QStringList() << QStringLiteral("folder-conflict-*"),
                                                       QDir::Dirs | QDir::NoDotAndDotDot);
        QCOMPARE(copies.size(), 1);
        QFile saved(recovery.filePath(copies.first() + QStringLiteral("/sub/local.txt")));
        QVERIFY(saved.open(QIODevice::ReadOnly));
        QCOMPARE(saved.readAll(), QByteArray("local contents"));
        QVERIFY(QFileInfo::exists(recovery.filePath(copies.first()
                                                  + QStringLiteral("/sub/cloud.txt.aurooo"))));
        QVERIFY(network.independentBranches.isEmpty());
    }

    void typeConflictDoesNotMoveUnreviewedData_data()
    {
        QTest::addColumn<bool>("placeholder");
        QTest::newRow("ordinary folder") << false;
        QTest::newRow("folder with placeholder") << true;
    }

    void typeConflictDoesNotMoveUnreviewedData()
    {
        QFETCH(bool, placeholder);
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(QDir(client.m_sharedRoot).filePath(QStringLiteral("item"))));
        QString error;
        QFile child(QDir(client.m_sharedRoot).filePath(QStringLiteral("item/child")));
        QVERIFY(child.open(QIODevice::WriteOnly));
        QCOMPARE(child.write("before"), qint64(6));
        child.close();
        if (placeholder) {
            QByteArray hash;
            QVERIFY(SharedSnapshot::createPlaceholder(client.m_sharedRoot, client.m_accountId,
                QStringLiteral("item/cloud"), client.m_cacheRoot, &hash, &error));
        }
        QVERIFY(SharedSnapshot::scan(client.m_sharedRoot, client.m_accountId,
            &client.m_sharedLocalFiles, &client.m_sharedLocalDirectories, &error));
        client.m_sharedRemoteFiles.insert(QStringLiteral("item"), SyncPlanner::Remote("\"server\""));
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                 client.m_accountId, client.m_sharedBase, &error));
        QVERIFY(child.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(child.write("after"), qint64(5));
        child.close();
        QVERIFY(!client.resolveSharedTypeConflicts(QStringList{QStringLiteral("item")}, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(QFileInfo(QDir(client.m_sharedRoot).filePath(QStringLiteral("item"))).isDir());
        QVERIFY(QDir(client.m_sharedRoot).entryList(QStringList() << QStringLiteral("item.conflict-*"),
            QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty());
        QVERIFY(!QFileInfo::exists(QDir(root.path()).filePath(QStringLiteral(".AuroOo-recovery"))));
        QVERIFY(network.urls.isEmpty());
    }

    void independentBranchDoesNotResolveTypeConflict_data()
    {
        QTest::addColumn<bool>("remoteDirectory");
        QTest::addColumn<bool>("late");
        QTest::newRow("local directory") << false << false;
        QTest::newRow("remote directory") << true << false;
        QTest::newRow("remote type changed during branch upload") << true << true;
    }

    void independentBranchDoesNotResolveTypeConflict()
    {
        QFETCH(bool, remoteDirectory);
        QFETCH(bool, late);
        QTemporaryDir root;
        MockNetwork network;
        network.storeIndependentBranches = true;
        network.holdIndependentBranch = late;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString path = QStringLiteral("file.txt");
        if (!remoteDirectory) {
            QVERIFY(QDir().mkpath(QDir(client.m_sharedRoot).filePath(path)));
            client.m_sharedLocalDirectories.insert(path);
            client.m_sharedRemoteFiles.insert(path, SyncPlanner::Remote("\"v1\""));
        } else if (!late) {
            client.m_sharedRemoteDirectories.insert(path, SyncPlanner::Remote("\"directory\""));
        }
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                 client.m_accountId, client.m_sharedBase, &error));
        const QString directory = QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-type"));
        QVERIFY(QDir().mkpath(directory));
        QFile copy(QDir(directory).filePath(path));
        QVERIFY(copy.open(QIODevice::WriteOnly));
        QCOMPARE(copy.write("opened"), qint64(6));
        copy.close();
        QVERIFY(rememberCopy(client, path, directory, "\"v1\"", &error));
        QVERIFY(copy.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(copy.write("edited"), qint64(6));
        copy.close();
        client.m_independentCopyConflicts.insert(path);
        client.m_sharedPlan = {SyncPlanner::Change{path, SyncPlanner::Conflict, QByteArray(), QByteArray()}};
        client.m_sharedReviewFingerprint = client.sharedSnapshotFingerprint();
        client.confirmSharedSync();
        if (late) {
            QTRY_VERIFY(!network.heldReplies.isEmpty());
            client.m_sharedRemoteDirectories.insert(path, SyncPlanner::Remote("\"directory\""));
            network.heldReplies.constBegin().value()->complete();
        }
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QVERIFY(!client.errorMessage().isEmpty());
        if (!late) {
            QVERIFY(network.urls.isEmpty());
            QCOMPARE(client.m_sharedPlan.size(), 1);
            QCOMPARE(client.m_sharedPlan.first().action, SyncPlanner::Conflict);
        } else {
            for (const QUrl &url : network.urls)
                QVERIFY(url.path().contains(QStringLiteral(".conflict-")));
            QCOMPARE(network.independentBranches.size(), 1);
        }
        QVERIFY(copy.open(QIODevice::ReadOnly));
        QCOMPARE(copy.readAll(), QByteArray("edited"));
        if (!remoteDirectory)
            QVERIFY(QFileInfo(QDir(client.m_sharedRoot).filePath(path)).isDir());
        QFile record(QDir(client.m_cacheRoot).filePath(
            QStringLiteral("independent-copies/.AuroOo-open-type.json")));
        QVERIFY(record.open(QIODevice::ReadOnly));
        QVERIFY(QJsonDocument::fromJson(record.readAll()).object()
                    .value(QStringLiteral("materialize")).toBool());
    }

    void independentCopyIgnoresOtherEditorFiles()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.aurooo");
        network.etags.insert(url, QByteArray("\"v2\""));
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString directory = QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-test"));
        QVERIFY(QDir().mkpath(directory));
        QFile copy(QDir(directory).filePath(QStringLiteral("file.aurooo")));
        QVERIFY(copy.open(QIODevice::WriteOnly));
        QCOMPARE(copy.write("original"), qint64(8));
        copy.close();
        QString error;
        QVERIFY(rememberCopy(client, QStringLiteral("file.aurooo"), directory,
                                               QByteArray("\"v1\""), &error));
        QVERIFY(copy.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(copy.write("edited"), qint64(6));
        copy.close();
        QVERIFY(QFile::link(root.path(), QDir(directory).filePath(QStringLiteral("editor-link"))));
        client.m_sharedScanBusy = true;
        client.m_independentCopiesProcessed = true;
        client.m_sharedRemoteFiles.insert(QStringLiteral("file.aurooo"), SyncPlanner::Remote("\"v1\""));
        client.startIndependentCopySync();
        QTRY_VERIFY(!client.m_sharedScanBusy);
        QCOMPARE(network.uploadedBody, QByteArray("edited"));
    }

    void independentCopyDoesNotFollowReplacedFileSymlink()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        const QString directory = QDir(root.path()).filePath(QStringLiteral(".AuroOo-open-test"));
        QVERIFY(QDir().mkpath(directory));
        const QString target = QDir(directory).filePath(QStringLiteral("file.txt"));
        QFile copy(target);
        QVERIFY(copy.open(QIODevice::WriteOnly));
        QCOMPARE(copy.write("original"), qint64(8));
        copy.close();
        QString error;
        QVERIFY(rememberCopy(client, QStringLiteral("file.txt"), directory,
                                               QByteArray("\"v1\""), &error));
        QVERIFY(copy.remove());
        QVERIFY(QFile::link(QDir(root.path()).filePath(QStringLiteral("missing")), target));
        client.m_sharedScanBusy = true;
        client.m_independentCopiesProcessed = true;
        client.startIndependentCopySync();
        QTRY_VERIFY(!client.m_sharedScanBusy);
        QVERIFY(!client.errorMessage().isEmpty());
        QVERIFY(network.uploadedBody.isEmpty());
    }

    void independentCopyScanDoesNotBlockOpeningAnotherFile()
    {
        QThreadPool *pool = QThreadPool::globalInstance();
        const int previousLimit = pool->maxThreadCount();
        pool->setMaxThreadCount(1);
        QSemaphore started;
        QSemaphore release;
        const QFuture<void> blocked = QtConcurrent::run([&started, &release]() {
            started.release();
            release.tryAcquire(1, 10000);
        });
        struct Cleanup {
            QSemaphore &release;
            QFuture<void> future;
            QThreadPool *pool;
            int previousLimit;
            ~Cleanup() {
                release.release();
                future.waitForFinished();
                pool->setMaxThreadCount(previousLimit);
                QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
            }
        } cleanup{release, blocked, pool, previousLimit};
        QVERIFY(started.tryAcquire(1, 5000));

        QTemporaryDir root;
        MockNetwork network;
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.downloads.insert(url, QByteArray("content"));
        network.etags.insert(url, QByteArray("\"v1\""));
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        client.m_sharedScanBusy = true;
        client.m_independentCopiesProcessed = true;
        client.startIndependentCopySync();
        QDesktopServices::setUrlHandler(QStringLiteral("file"), this, "open");
        client.openFile(QStringLiteral("file.txt"), QStringLiteral("file.txt"));
        QVERIFY(network.urls.contains(QUrl(QStringLiteral("https://cloud.example.test") + url)));
        bool timerFired = false;
        QTimer::singleShot(0, [&timerFired]() { timerFired = true; });
        QTRY_VERIFY(timerFired);
        QVERIFY(client.m_sharedScanBusy);
        QTRY_COMPARE(opened.size(), 1);
        release.release();
        QTRY_VERIFY(!client.m_sharedScanBusy);
    }

    void canceledIndependentOpenDoesNotLaunchAfterPreparation()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.downloads.insert(url, QByteArray("content"));
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        client.m_openPreparationPool.setMaxThreadCount(1);
        QSemaphore started;
        QSemaphore release;
        const QFuture<void> blocked = QtConcurrent::run(&client.m_openPreparationPool,
            [&started, &release]() {
                started.release();
                release.tryAcquire(1, 10000);
            });
        struct Cleanup {
            QSemaphore &release;
            QFuture<void> future;
            ~Cleanup() {
                release.release();
                future.waitForFinished();
                QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
            }
        } cleanup{release, blocked};
        QVERIFY(started.tryAcquire(1, 5000));
        client.m_sharedScanBusy = true;
        QDesktopServices::setUrlHandler(QStringLiteral("file"), this, "open");
        client.openFile(QStringLiteral("file.txt"), QStringLiteral("file.txt"));
        QTRY_VERIFY(client.m_activeOpenDownloads.isEmpty());
        client.cancelIndependentOpens();
        release.release();
        QVERIFY(client.m_openPreparationPool.waitForDone(5000));
        QCoreApplication::processEvents();
        QVERIFY(opened.isEmpty());
        QVERIFY(QDir(QDir(client.m_cacheRoot).filePath(QStringLiteral("independent-copies")))
                    .entryList(QStringList() << QStringLiteral("*.json"),
                               QDir::Files | QDir::Hidden).isEmpty());
    }

    void openingFileDownloadsWhileAnotherProcessHoldsLock()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString fileUrl = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.downloads.insert(fileUrl, QByteArray("content"));
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QLockFile lock(QDir(client.m_cacheRoot).filePath(QStringLiteral("sync.lock")));
        QVERIFY(lock.tryLock());
        QDesktopServices::setUrlHandler(QStringLiteral("file"), this, "open");
        client.openFile(QStringLiteral("file.txt"), QStringLiteral("file.txt"));
        QCOMPARE(network.urls.last().path(), fileUrl);
        QTRY_COMPARE(opened.size(), 1);
        QVERIFY(lock.isLocked());
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    }

    void independentOpenIsCancelledOnAccountChange()
    {
        QTemporaryDir root;
        MockNetwork network;
        const QString fileUrl = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.downloads.insert(fileUrl, QByteArray("content"));
        network.heldPaths.insert(fileUrl);
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        client.m_sharedScanBusy = true;
        QDesktopServices::setUrlHandler(QStringLiteral("file"), this, "open");
        client.openFile(QStringLiteral("file.txt"), QStringLiteral("file.txt"));
        QVERIFY(network.heldReplies.contains(fileUrl));
        client.cancelIndependentOpens();
        QCoreApplication::processEvents();
        QVERIFY(opened.isEmpty());
        QVERIFY(client.m_openReplies.isEmpty());
        QVERIFY(client.m_activeOpenDownloads.isEmpty());
        QDesktopServices::unsetUrlHandler(QStringLiteral("file"));
    }

    void opensPreviouslyDownloadedSharedFileOffline_data()
    {
        QTest::addColumn<bool>("syncBusy");
        QTest::newRow("idle") << false;
        QTest::newRow("busy") << true;
    }

    void opensPreviouslyDownloadedSharedFileOffline()
    {
        QFETCH(bool, syncBusy);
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
        client.m_sharedScanBusy = syncBusy;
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
        network.heldPaths.insert(url);
        client.previewSharedSync();
        QTRY_VERIFY(network.heldReplies.contains(url));
        QCOMPARE(review.count(), 0);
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
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QFile old(QDir(client.m_sharedRoot).filePath(QStringLiteral("old.txt")));
        QVERIFY(old.open(QIODevice::WriteOnly));
        QCOMPARE(old.write("old"), qint64(3));
        old.close();
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("old.txt"), baseline);
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        QSettings().setValue(client.accountSetting("offline/pins"),
                             QVariantMap{{QStringLiteral("file.txt"), false}});
        QSettings().setValue(client.accountSetting("offline/pinRevision"), 1);
        QSettings().setValue(client.accountSetting("offline/pinsDirty"), true);
        client.confirmSharedSync();
        QCOMPARE(review.count(), 1);
        QVERIFY(!client.m_sharedApplyPending);
        QVERIFY(!client.errorMessage().isEmpty());
        QVERIFY(!client.offlineListSynced());
        QVERIFY(old.exists());
    }

    void pinnedFolderDownloadsFutureChildrenAutomatically()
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
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        QFile firstFile(QDir(client.m_sharedRoot).filePath(QStringLiteral("folder/first.txt")));
        QVERIFY(firstFile.open(QIODevice::ReadOnly));
        QCOMPARE(firstFile.readAll(), QByteArray("one"));
        network.listingBodies[folderUrl] = folderSelf + first + second + "</d:multistatus>";
        client.previewSharedSync();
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

    void partialPlaceholderBatchPersistsCompletedItems()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QFile collision(QDir(client.m_sharedRoot).filePath(QStringLiteral("second.txt")));
        QVERIFY(collision.open(QIODevice::WriteOnly));
        QCOMPARE(collision.write("keep"), qint64(4));
        collision.close();
        client.m_sharedPlan.append(SyncPlanner::Change{
            QStringLiteral("first.txt"), SyncPlanner::CreatePlaceholder, "\"v1\"", QByteArray()});
        client.m_sharedPlan.append(SyncPlanner::Change{
            QStringLiteral("second.txt"), SyncPlanner::CreatePlaceholder, "\"v2\"", QByteArray()});
        client.m_sharedApplyPending = true;
        client.applyReviewedSharedSync();
        QVERIFY(!client.m_sharedApplyPending);
        QVERIFY(!client.errorMessage().isEmpty());
        QVERIFY(QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("first.txt.aurooo"))));
        QVERIFY(collision.open(QIODevice::ReadOnly));
        QCOMPARE(collision.readAll(), QByteArray("keep"));
        SharedState::State saved;
        QString error;
        QCOMPARE(SharedState::load(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                   client.m_accountId, &saved, &error), SharedState::Loaded);
        QVERIFY(saved.files.contains(QStringLiteral("first.txt")));
        QVERIFY(!saved.files.contains(QStringLiteral("second.txt")));
    }

    void largePlaceholderBatchPersistsAllItems()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        for (int i = 0; i < 1000; ++i) {
            client.m_sharedPlan.append(SyncPlanner::Change{
                QStringLiteral("file-%1.txt").arg(i), SyncPlanner::CreatePlaceholder,
                "\"v1\"", QByteArray()});
        }
        client.m_sharedApplyPending = true;
        client.applyReviewedSharedSync();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        SharedState::State saved;
        QString error;
        QCOMPARE(SharedState::load(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                   client.m_accountId, &saved, &error), SharedState::Loaded);
        QCOMPARE(saved.files.size(), 1000);
        for (int i = 0; i < 1000; ++i)
            QVERIFY(QFileInfo::exists(QDir(client.m_sharedRoot).filePath(
                QStringLiteral("file-%1.txt.aurooo").arg(i))));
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
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        SharedState::State state;
        QCOMPARE(SharedState::load(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                   client.m_accountId, &state, &error), SharedState::Loaded);
        QCOMPARE(state.files.value(QStringLiteral("file.txt")).hash, hash);
        QCOMPARE(state.files.value(QStringLiteral("file.txt")).etag, QByteArray("\"v1\""));
    }

    void changedLocalFileCannotBeDeletedAfterReview()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/old.txt");
        network.listingStatuses.insert(url, 404);
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("old.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("old"), qint64(3));
        local.close();
        SharedState::State state;
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = "\"v1\"";
        baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        state.files.insert(QStringLiteral("old.txt"), baseline);
        QString error;
        QVERIFY(SharedState::save(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  client.m_accountId, state, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        QVERIFY(local.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(local.write("changed"), qint64(7));
        local.close();
        client.confirmSharedSync();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QVERIFY(!client.errorMessage().isEmpty());
        QVERIFY(local.open(QIODevice::ReadOnly));
        QCOMPARE(local.readAll(), QByteArray("changed"));
    }

    void localFoldersAreCreatedConditionallyOnServer()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(root.path()).filePath(QStringLiteral("public"));
        QVERIFY(QDir().mkpath(QDir(client.m_sharedRoot).filePath(QStringLiteral("folder/child"))));
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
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
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QCOMPARE(applied.count(), 0);
        QVERIFY(client.errorMessage().contains(QStringLiteral("412")));
        QVERIFY(QFileInfo(folder).isDir());
    }

    void unresolvedConflictKeepsReviewAfterConfirmation()
    {
        QTemporaryDir root;
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(root.path()).filePath(QStringLiteral("private")));
        client.m_sharedPlan.append(SyncPlanner::Change{
            QStringLiteral("file.txt"), SyncPlanner::Conflict, {}, {}});
        client.m_sharedChanges.append(QVariantMap{
            {QStringLiteral("path"), QStringLiteral("file.txt")},
            {QStringLiteral("action"), QStringLiteral("conflict")}});
        client.m_sharedReviewFingerprint = QByteArray("reviewed");

        client.confirmSharedSync();

        QVERIFY(!client.errorMessage().isEmpty());
        QCOMPARE(client.m_sharedPlan.size(), 1);
        QCOMPARE(client.sharedSyncChanges().size(), 1);
        QVERIFY(!client.m_sharedApplyPending);
        QVERIFY(!client.m_sharedApplyLock);
        QVERIFY(network.operations.isEmpty());
    }

    void newLocalFileUploadsConditionally()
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
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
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
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QCOMPARE(applied.count(), 0);
        QVERIFY(!client.errorMessage().isEmpty());
        QVERIFY(local.open(QIODevice::ReadOnly));
        QCOMPARE(local.readAll(), QByteArray("my content"));
        SharedState::State state;
        QString error;
        QCOMPARE(SharedState::load(QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                   client.m_accountId, &state, &error), SharedState::Loaded);
        QVERIFY(!state.files.contains(QStringLiteral("new.txt")));
    }

    void changedFileUploadsWithItsObservedVersion()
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
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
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
        const QString rootPath = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        network.heldPaths.insert(rootPath);
        client.previewSharedSync();
        QTRY_VERIFY(network.heldReplies.contains(rootPath));
        QVERIFY(local.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(local.write("changed"), qint64(7));
        local.close();
        network.heldReplies.value(rootPath)->complete();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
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
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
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
        network.listingStatuses.insert(
            QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt"), 404);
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
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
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
        network.listingStatuses.insert(
            QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt"), 404);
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

    void deletionConflictPreservesChangedCopy_data()
    {
        QTest::addColumn<bool>("remoteChanged");
        QTest::newRow("remote changed") << true;
        QTest::newRow("local changed") << false;
    }

    void deletionConflictPreservesChangedCopy()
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
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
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

    void simultaneousEditsKeepBothVersions_data()
    {
        QTest::addColumn<bool>("hadBaseline");
        QTest::addColumn<bool>("materializedBase");
        QTest::newRow("both changed") << true << true;
        QTest::newRow("independently created") << false << true;
        QTest::newRow("placeholder replaced by local file") << true << false;
    }

    void simultaneousEditsKeepBothVersions()
    {
        QFETCH(bool, hadBaseline);
        QFETCH(bool, materializedBase);
        QTemporaryDir root;
        MockNetwork network;
        network.storeIndependentBranches = true;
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
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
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
        QCOMPARE(state.files.value(copyPath).hash, hash);
        QCOMPARE(network.independentBranches.value(
            QStringLiteral("/nextcloud/remote.php/dav/files/alice/") + copyPath),
            QByteArray("local"));
        const int upload = network.operations.lastIndexOf(QNetworkAccessManager::PutOperation);
        QVERIFY(upload >= 0);
        QCOMPARE(network.urls.at(upload).path(), QStringLiteral("/nextcloud/remote.php/dav/files/alice/") + copyPath);
        QCOMPARE(network.conditions.at(upload), QByteArray("*"));
    }

    void conflictUploadFailureKeepsBothForRetry()
    {
        QTemporaryDir root;
        MockNetwork network;
        network.uploadStatus = 412;
        network.listingBody = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"v2"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)";
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt");
        network.downloads.insert(url, "server");
        network.etags.insert(url, "\"v2\"");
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
        client.previewSharedSync();
        QTRY_VERIFY(!client.errorMessage().isEmpty());
        QVERIFY(local.open(QIODevice::ReadOnly));
        QCOMPARE(local.readAll(), QByteArray("server"));
        const QByteArray hash = QCryptographicHash::hash("local", QCryptographicHash::Sha256).toHex();
        const QString copyPath = QStringLiteral("file.txt.conflict-")
            + QString::fromLatin1(hash.left(12)) + QStringLiteral(".txt");
        QFile copy(QDir(client.m_sharedRoot).filePath(copyPath));
        QVERIFY(copy.open(QIODevice::ReadOnly));
        QCOMPARE(copy.readAll(), QByteArray("local"));
        copy.close();
        network.uploadStatus = 201;
        network.etags.insert(QStringLiteral("/nextcloud/remote.php/dav/files/alice/") + copyPath,
                             "\"conflict\"");
        client.setErrorMessage(QString());
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(applied.count(), 1);
        QCOMPARE(network.uploadedBody, QByteArray("local"));
        const int upload = network.operations.lastIndexOf(QNetworkAccessManager::PutOperation);
        QCOMPARE(network.conditions.at(upload), QByteArray("*"));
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
        client.previewSharedSync();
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
        network.listingStatuses.insert(
            QStringLiteral("/nextcloud/remote.php/dav/files/alice/file.txt"), 404);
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
        const QString base = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        network.listingStatuses.insert(base + QStringLiteral("a/"), 404);
        network.listingStatuses.insert(base + QStringLiteral("a/b/"), 404);
        network.listingStatuses.insert(base + QStringLiteral("a/b/file.txt"), 404);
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
        network.rejectCollectionEtags = true;
        const QString rootUrl = QStringLiteral("/nextcloud/remote.php/dav/files/alice/");
        const QString folderUrl = rootUrl + QStringLiteral("folder/");
        const QString fileUrl = folderUrl + QStringLiteral("file.txt");
        network.listingBodies.insert(rootUrl,
            R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response><d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"folder-v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>)");
        const QByteArray self = R"(<d:multistatus xmlns:d="DAV:"><d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/</d:href><d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype><d:getetag>"folder-v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>)";
        const QByteArray file = R"(<d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/file.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"file-v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>)";
        const QByteArray secondFile = R"(<d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/second.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"file-v1"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>)";
        const QByteArray added = R"(<d:response><d:href>/nextcloud/remote.php/dav/files/alice/folder/new.txt</d:href><d:propstat><d:prop><d:resourcetype/><d:getetag>"new"</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>)";
        network.listingBodies.insert(folderUrl, self + file + secondFile + "</d:multistatus>");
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
        state.files.insert(QStringLiteral("folder/second.txt"), baseline);
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        QString error;
        QVERIFY(SharedState::save(statePath, client.m_accountId, state, &error));
        QSignalSpy review(&client, &NextcloudClient::sharedReviewReady);
        QSignalSpy applied(&client, &NextcloudClient::sharedSyncApplied);
        client.previewSharedSync();
        QTRY_COMPARE(review.count(), 1);
        QCOMPARE(client.sharedSyncChanges().size(), 3);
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
        const bool succeeds = !newChild && folderStatus == 204 && strongEtag;
        QCOMPARE(applied.count(), succeeds ? 1 : 0);
        if (succeeds || (!newChild && strongEtag))
            QVERIFY(folderDelete >= 0);
        else
            QCOMPARE(folderDelete, -1);
        if (folderDelete >= 0)
            QCOMPARE(network.matchConditions.at(folderDelete), QByteArray("*"));
        QCOMPARE(SharedState::load(statePath, client.m_accountId, &state, &error), SharedState::Loaded);
        QVERIFY(!state.files.contains(QStringLiteral("folder/file.txt")));
        QVERIFY(!state.files.contains(QStringLiteral("folder/second.txt")));
        QCOMPARE(state.directories.contains(QStringLiteral("folder")), !succeeds);
        QCOMPARE(client.errorMessage().isEmpty(), succeeds);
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
        const QString url = QStringLiteral("/nextcloud/remote.php/dav/files/alice/folder/");
        network.listingStatuses.insert(url, 404);
        network.heldPaths.insert(url);
        client.confirmSharedSync();
        QVERIFY(network.heldReplies.contains(url));
        QFile created(QDir(client.m_sharedRoot).filePath(QStringLiteral("folder/new.txt")));
        QVERIFY(created.open(QIODevice::WriteOnly));
        QCOMPARE(created.write("new"), qint64(3));
        created.close();
        network.heldPaths.remove(url);
        network.heldReplies.value(url)->complete();
        QTRY_VERIFY(!client.m_sharedApplyPending);
        QVERIFY(!client.errorMessage().isEmpty());
        QVERIFY(created.open(QIODevice::ReadOnly));
        QCOMPARE(created.readAll(), QByteArray("new"));
    }

    void interruptedCrossMountRecovery_data()
    {
        QTest::addColumn<bool>("replacement");
        QTest::newRow("removal") << false;
        QTest::newRow("replacement") << true;
    }

    void interruptedCrossMountRecovery()
    {
#ifdef Q_OS_LINUX
        QFETCH(bool, replacement);
        QTemporaryDir publicParent(QStringLiteral("/dev/shm/aurooo-recovery-test-XXXXXX"));
        QTemporaryDir privateParent;
        if (!publicParent.isValid() || !privateParent.isValid())
            QSKIP("Separate temporary filesystems are unavailable");
        struct stat publicStat;
        struct stat privateStat;
        QVERIFY(::stat(QFile::encodeName(publicParent.path()).constData(), &publicStat) == 0);
        QVERIFY(::stat(QFile::encodeName(privateParent.path()).constData(), &privateStat) == 0);
        if (publicStat.st_dev == privateStat.st_dev)
            QSKIP("Temporary directories are on the same filesystem");
        MockNetwork network;
        NextcloudClient client(nullptr, &network);
        prepareSync(client, QDir(privateParent.path()).filePath(QStringLiteral("private")));
        client.m_sharedRoot = QDir(publicParent.path()).filePath(QStringLiteral("AuroOo"));
        const QString recovery = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-recovery"));
        QVERIFY(QDir().mkpath(client.m_sharedRoot));
        QVERIFY(QDir().mkpath(recovery));
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("old"), qint64(3));
        local.close();
        SharedState::PendingRemoval pending;
        pending.path = QStringLiteral("file.txt");
        pending.backupName = QStringLiteral("backup");
        pending.baseline.materialized = true;
        pending.baseline.etag = "\"v1\"";
        pending.baseline.hash = QCryptographicHash::hash("old", QCryptographicHash::Sha256).toHex();
        if (replacement) {
            pending.stagedName = QStringLiteral("staged");
            pending.newEtag = "\"v2\"";
            pending.newHash = QCryptographicHash::hash("new", QCryptographicHash::Sha256).toHex();
            QFile staged(QDir(recovery).filePath(pending.stagedName));
            QVERIFY(staged.open(QIODevice::WriteOnly));
            QCOMPARE(staged.write("new"), qint64(3));
        }
        client.m_sharedBase.files.insert(pending.path, pending.baseline);
        const QString statePath = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
        const QString journal = QDir(client.m_cacheRoot).filePath(QStringLiteral("shared-removal.json"));
        QString error;
        QVERIFY2(SharedState::save(statePath, client.m_accountId, client.m_sharedBase, &error),
                 qPrintable(error));
        QVERIFY2(SharedState::savePendingRemoval(journal, client.m_accountId, pending, &error),
                 qPrintable(error));
        QVERIFY2(SharedSnapshot::quarantineFile(client.m_sharedRoot, pending.path, pending.baseline.hash,
                                                 recovery, pending.backupName, &error), qPrintable(error));
        QFile duplicate(QDir(recovery).filePath(pending.backupName));
        QVERIFY(duplicate.open(QIODevice::WriteOnly));
        QCOMPARE(duplicate.write("duplicate"), qint64(9));
        duplicate.close();
        QVERIFY(!client.recoverSharedRemoval(&error));
        QVERIFY(QFileInfo::exists(journal));
        QVERIFY(duplicate.open(QIODevice::ReadOnly));
        QCOMPARE(duplicate.readAll(), QByteArray("duplicate"));
        duplicate.close();
        QVERIFY(duplicate.remove());
        QVERIFY2(client.recoverSharedRemoval(&error), qPrintable(error));
        QVERIFY(!QFileInfo::exists(journal));
        QFile backup(QDir(publicParent.path()).filePath(QStringLiteral(".AuroOo-recovery/backup")));
        QVERIFY(backup.open(QIODevice::ReadOnly));
        QCOMPARE(backup.readAll(), QByteArray("old"));
        if (replacement) {
            QVERIFY(local.open(QIODevice::ReadOnly));
            QCOMPARE(local.readAll(), QByteArray("new"));
        } else {
            QVERIFY(!local.exists());
        }
#else
        QSKIP("Linux filesystems required");
#endif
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
        client.m_sharedBase = state;
        QVERIFY2(client.recoverSharedRemoval(&error), qPrintable(error));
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
        QFile local(QDir(client.m_sharedRoot).filePath(QStringLiteral("file.txt")));
        QVERIFY(local.open(QIODevice::WriteOnly));
        QCOMPARE(local.write("restored"), qint64(8));
        local.close();
        client.confirmSharedSync();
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

    void backgroundSharedScanCreatesPlaceholders()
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
        QVERIFY(QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("new.txt.aurooo"))));
        QSettings settings;
        settings.sync();
        QCOMPARE(settings.value(client.accountSetting(
                     QStringLiteral("shared/detectedChanges"))).toInt(), 0);
        QVERIFY(settings.contains(client.accountSetting(QStringLiteral("shared/lastChecked"))));
        client.m_isBackgroundSync = false;
        client.readBackgroundSharedStatus();
        QVERIFY(!client.syncStatus().isEmpty());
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
        QVERIFY(QFileInfo(client.m_sharedRoot).isDir());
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
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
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
        QSettings().setValue(client.accountSetting("offline/pins"), QVariantMap());
        client.previewSharedSync();
        QTRY_VERIFY(!client.m_sharedScanBusy && !client.m_sharedApplyPending);
        QVERIFY2(client.errorMessage().isEmpty(), qPrintable(client.errorMessage()));
        QVERIFY(QFileInfo::exists(QDir(client.m_sharedRoot).filePath(QStringLiteral("folder/new.txt.aurooo"))));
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
        client.m_davUrl = QUrl("https://other.example.test/nextcloud/remote.php/dav/");
        client.m_collectionUrl = QUrl("https://other.example.test/nextcloud/remote.php/dav/files/alice/");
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
        QVERIFY(QFileInfo(client.m_sharedRoot).isDir());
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
        client.m_backgroundTaskState = RuntimeManager::Task::NotRunning;
        client.configureBackgroundTask();
        QCOMPARE(client.m_backgroundTask.maximumRunningTime(), 15 * 60);
        QCOMPARE(client.m_backgroundTask.interval(), 15 * 60);
        QVERIFY(client.m_backgroundTask.autostart());
        QCOMPARE(client.backgroundDeadlineSeconds(), 14 * 60);
    }

    void schedulingRetriesWithShorterRuntimeAndReportsFailure()
    {
        QTemporaryDir cache;
        QVERIFY(cache.isValid());
        NextcloudClient client;
        prepareSync(client, cache.path());
        client.m_tokenLogin = true;
        client.m_backgroundTaskState = RuntimeManager::Task::NotRunning;
        client.configureBackgroundTask();
        const quint64 requestId = client.m_requestId;
        const RuntimeManager::Error rejected(RuntimeManager::Error::InvalidParameters,
                                              QStringLiteral("runningtime cannot be more than 60 seconds"));
        client.handleBackgroundScheduleResult(rejected, requestId, 15 * 60);
        QCOMPARE(client.m_backgroundTask.maximumRunningTime(), 60);
        QCOMPARE(client.m_backgroundTask.interval(), 15 * 60);
        QCOMPARE(client.backgroundDeadlineSeconds(), 55);
        QVERIFY(client.m_scheduleRequested);
        QVERIFY(client.secureStorageWarning().isEmpty());

        NextcloudClient worker;
        prepareSync(worker, cache.path());
        QCOMPARE(worker.backgroundDeadlineSeconds(), 55);

        client.handleBackgroundScheduleResult(rejected, requestId, 60);
        QVERIFY(!client.m_scheduleRequested);
        QVERIFY(client.secureStorageWarning().contains(QStringLiteral("error 4")));
        QVERIFY(client.secureStorageWarning().contains(QStringLiteral("runningtime")));
    }

    void schedulingDoesNotRetryUnrelatedErrorsOrStaleResponses()
    {
        QTemporaryDir cache;
        QVERIFY(cache.isValid());
        NextcloudClient client;
        prepareSync(client, cache.path());
        client.m_tokenLogin = true;
        client.m_backgroundTaskState = RuntimeManager::Task::NotRunning;
        client.configureBackgroundTask();
        const quint64 requestId = client.m_requestId;
        client.handleBackgroundScheduleResult(
            RuntimeManager::Error(RuntimeManager::Error::InvalidParameters), requestId + 1, 15 * 60);
        QCOMPARE(client.m_backgroundTask.maximumRunningTime(), 15 * 60);
        QVERIFY(client.m_scheduleRequested);
        client.handleBackgroundScheduleResult(
            RuntimeManager::Error(RuntimeManager::Error::PermissionDenied), requestId, 15 * 60);
        QCOMPARE(client.m_backgroundTask.maximumRunningTime(), 15 * 60);
        QVERIFY(!client.m_scheduleRequested);
        QVERIFY(client.secureStorageWarning().contains(QStringLiteral("error 6")));
    }

    void waitingBackgroundScheduleIsMigratedBeforeRecordingVersion()
    {
        QTemporaryDir cache;
        NextcloudClient client;
        prepareSync(client, cache.path());
        client.m_tokenLogin = true;
        client.m_backgroundTaskState = RuntimeManager::Task::Waiting;
        const QString versionKey = client.accountSetting(
            QStringLiteral("offline/backgroundScheduleVersion"));
        client.configureBackgroundTask();
        QVERIFY(client.m_scheduleMigrationPending);
        QVERIFY(!QSettings().contains(versionKey));
        emit client.m_backgroundTask.stateChanged(RuntimeManager::Task::NotRunning);
        QVERIFY(client.m_scheduleRequested);
        QCOMPARE(client.m_backgroundTask.maximumRunningTime(), 15 * 60);
        QVERIFY(!QSettings().contains(versionKey));
        emit client.m_backgroundTask.stateChanged(RuntimeManager::Task::Waiting);
        QCOMPARE(QSettings().value(versionKey).toInt(), 2);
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
        QVERIFY(client.storageQuota().value("unlimited").toBool());
    }

    void appBarCacheRestoresBeforeReconnectionAndIsAccountScoped()
    {
        QTemporaryDir cache;
        MockNetwork network;
        network.mockProfile = true;
        network.profileBody = R"({"ocs":{"meta":{"status":"ok"},"data":{"display-name":"Alice Example"}}})";
        network.quotaBody = R"({"ocs":{"meta":{"status":"ok"},"data":{"quota":{"used":1024,"free":3072,"total":4096,"quota":4096}}}})";
        {
            NextcloudClient client(nullptr, &network);
            prepareSync(client, cache.path());
            client.m_pendingUsername = QStringLiteral("alice");
            client.m_pendingPassword = QStringLiteral("dedicated-token");
            client.m_tokenLogin = true;
            QVERIFY(client.saveCredentials());
            client.loadProfile();
            client.refreshQuota();
            QTRY_COMPARE(client.profileDisplayName(), QStringLiteral("Alice Example"));
            QTRY_VERIFY(!client.m_quotaRequestInFlight);
            QCOMPARE(client.storageQuota().value("used").toLongLong(), qlonglong(1024));
        }

        const QString principal = QStringLiteral("/nextcloud/remote.php/dav/");
        network.heldPaths.insert(principal);
        NextcloudClient restored(nullptr, &network);
        restored.resumeLogin();
        QVERIFY(restored.authenticated());
        QVERIFY(restored.busy());
        QCOMPARE(restored.profileDisplayName(), QStringLiteral("Alice Example"));
        QCOMPARE(restored.storageQuota().value("used").toLongLong(), qlonglong(1024));
        QVERIFY(network.heldReplies.contains(principal));
        network.heldReplies.value(principal)->abort();
        QTRY_VERIFY(!restored.busy());
        restored.retryConnection();
        QCOMPARE(restored.profileDisplayName(), QStringLiteral("Alice Example"));
        QCOMPARE(restored.storageQuota().value("used").toLongLong(), qlonglong(1024));
        network.profileBody = R"({"ocs":{"meta":{"status":"ok"},"data":{"display-name":"Alice Updated"}}})";
        network.quotaBody = R"({"ocs":{"meta":{"status":"ok"},"data":{"quota":{"used":2048,"free":2048,"total":4096,"quota":4096}}}})";
        network.heldPaths.remove(principal);
        network.heldReplies.value(principal)->complete();
        QTRY_VERIFY(restored.onlineReady());
        QTRY_COMPARE(restored.profileDisplayName(), QStringLiteral("Alice Updated"));
        restored.refreshQuota();
        QTRY_VERIFY(!restored.m_quotaRequestInFlight);
        QCOMPARE(restored.storageQuota().value("used").toLongLong(), qlonglong(2048));

        NextcloudClient other(nullptr, &network);
        prepareSync(other, cache.path());
        QCOMPARE(other.profileDisplayName(), QStringLiteral("Alice Updated"));
        QVERIFY(!other.storageQuota().isEmpty());
        other.m_pendingUsername = QStringLiteral("bob");
        other.m_collectionUrl = QUrl("https://cloud.example.test/nextcloud/remote.php/dav/files/bob/");
        QVERIFY(other.selectAccount());
        QCOMPARE(other.profileDisplayName(), QStringLiteral("bob"));
        QVERIFY(other.storageQuota().isEmpty());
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
        for (const auto operation : network.operations)
            QCOMPARE(operation, QNetworkAccessManager::GetOperation);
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

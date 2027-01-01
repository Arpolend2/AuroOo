#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQuickItem>
#include <QQuickView>
#include <QWheelEvent>
#include <QTranslator>
#include <QtTest>

class QQuickMouseEvent;

class ProgressClient : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QVariantMap downloadProgress READ downloadProgress NOTIFY changed)
    Q_PROPERTY(QVariantMap backgroundDownloadProgress READ backgroundDownloadProgress NOTIFY changed)
    Q_PROPERTY(QVariantMap uploadProgress READ uploadProgress NOTIFY changed)
    Q_PROPERTY(QVariantMap storageQuota READ storageQuota NOTIFY changed)
    Q_PROPERTY(QString profileDisplayName READ profileDisplayName NOTIFY changed)
    Q_PROPERTY(QUrl profileAvatarUrl READ profileAvatarUrl NOTIFY changed)
    Q_PROPERTY(QString lastActiveDirectory READ lastActiveDirectory NOTIFY changed)
    Q_PROPERTY(bool syncing READ syncing NOTIFY changed)
    Q_PROPERTY(bool backgroundSyncing READ backgroundSyncing NOTIFY changed)
    Q_PROPERTY(bool authenticated READ authenticated NOTIFY changed)
    Q_PROPERTY(bool onlineReady READ onlineReady NOTIFY changed)
    Q_PROPERTY(QString sessionNotice READ sessionNotice NOTIFY changed)
    Q_PROPERTY(bool persistentFeaturesAvailable READ persistentFeaturesAvailable NOTIFY changed)
    Q_PROPERTY(bool hasOfflinePins READ authenticated CONSTANT)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(bool serverConnected READ serverConnected NOTIFY changed)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY changed)
    Q_PROPERTY(QString syncStatus READ syncStatus NOTIFY changed)
    Q_PROPERTY(QString sharedSyncError READ sharedSyncError NOTIFY changed)
    Q_PROPERTY(bool sharedReviewRequired READ sharedReviewRequired NOTIFY changed)
    Q_PROPERTY(QString secureStorageWarning READ secureStorageWarning NOTIFY changed)
    Q_PROPERTY(bool offlineListSynced READ offlineListSynced NOTIFY changed)
    Q_PROPERTY(bool offlineSyncFailed READ offlineSyncFailed NOTIFY changed)
    Q_PROPERTY(bool fileOperationInProgress READ fileOperationInProgress NOTIFY changed)
    Q_PROPERTY(QVariantList recentFiles READ recentFiles NOTIFY changed)
    Q_PROPERTY(QString lastSync READ lastSync NOTIFY changed)
    Q_PROPERTY(QString sharedLastSync READ lastSync NOTIFY changed)
    Q_PROPERTY(bool sharedScanBusy READ sharedScanBusy NOTIFY changed)
    Q_PROPERTY(QVariantList sharedSyncChanges READ sharedSyncChanges NOTIFY changed)
public:
    QVariantMap progress;
    QVariantMap backgroundProgress;
    QVariantMap uploads;
    QVariantMap quota;
    QString profileName = QStringLiteral("Alice Example");
    QUrl avatarUrl;
    QString lastDirectory;
    int quotaRequests = 0;
    int coverRequests = 0;
    bool active = false;
    bool backgroundActive = false;
    bool folderOnly = false;
    bool emptyFolder = false;
    bool pinned = false;
    bool explicitPin = false;
    bool connected = true;
    bool synced = true;
    bool failed = false;
    bool fileOperation = false;
    bool online = true;
    bool authenticatedValue = true;
    bool persistentAvailable = true;
    bool busyValue = false;
    QString notice;
    QString syncStatusValue;
    QString sharedSyncErrorValue;
    bool reviewRequired = false;
    QString storageWarningValue;
    bool uploading = false;
    int syncRequests = 0;
    int confirmRequests = 0;
    bool sharedBusy = false;
    QVariantList sharedChanges;
    QVariantList recent;
    QString lastSyncValue;
    QString error;
    QStringList loadedPaths;
    QStringList refreshedPaths;
    QObject *refreshRequester = nullptr;
    int refreshSequence = 0;
    QString renamedPath;
    QString renamedName;
    QString deletedPath;
    QVariantList customFiles;
    QVariantMap downloadProgress() const { return progress; }
    QVariantMap backgroundDownloadProgress() const { return backgroundProgress; }
    QVariantMap uploadProgress() const { return uploads; }
    QVariantMap storageQuota() const { return quota; }
    QString profileDisplayName() const { return profileName; }
    QUrl profileAvatarUrl() const { return avatarUrl; }
    QString lastActiveDirectory() const { return lastDirectory; }
    bool syncing() const { return active; }
    bool backgroundSyncing() const { return backgroundActive; }
    bool authenticated() const { return authenticatedValue; }
    bool onlineReady() const { return online; }
    bool persistentFeaturesAvailable() const { return persistentAvailable; }
    QString sessionNotice() const { return notice; }
    bool serverConnected() const { return connected; }
    bool offlineListSynced() const { return synced; }
    bool offlineSyncFailed() const { return failed; }
    bool fileOperationInProgress() const { return fileOperation; }
    QString secureStorageWarning() const { return storageWarningValue; }
    QString syncStatus() const { return syncStatusValue; }
    QString sharedSyncError() const { return sharedSyncErrorValue; }
    bool sharedReviewRequired() const { return reviewRequired; }
    bool busy() const { return busyValue; }
    QString errorMessage() const { return error; }
    QVariantList recentFiles() const { return recent; }
    QString lastSync() const { return lastSyncValue; }
    bool sharedScanBusy() const { return sharedBusy; }
    QVariantList sharedSyncChanges() const { return sharedChanges; }
    Q_INVOKABLE void loadDirectory(const QString &path) { loadedPaths.append(path); }
    Q_INVOKABLE void refreshDirectory(const QString &path, QObject *requester, int sequence)
    {
        refreshedPaths.append(path);
        refreshRequester = requester;
        refreshSequence = sequence;
        if (!online)
            emit directoryRefreshFinished(requester, sequence, false);
    }
    Q_INVOKABLE void renameRemoteFile(const QString &path, const QString &name, bool)
    { renamedPath = path; renamedName = name; }
    Q_INVOKABLE void deleteRemoteFile(const QString &path, bool) { deletedPath = path; }
    Q_INVOKABLE void checkConnection() {}
    Q_INVOKABLE void retryConnection() {}
    Q_INVOKABLE void refreshQuota() { ++quotaRequests; }
    Q_INVOKABLE void setLastActiveDirectory(const QString &path) { lastDirectory = path; }
    Q_INVOKABLE void requestCoverUpload() { ++coverRequests; emit coverUploadRequested(); }
    Q_INVOKABLE void syncNow() { ++syncRequests; }
    Q_INVOKABLE void previewSharedSync() { ++syncRequests; }
    Q_INVOKABLE void confirmSharedSync() { ++confirmRequests; }
    Q_INVOKABLE void cancelSharedReview() {}
    Q_INVOKABLE QVariantList filesForPath(const QString &) const
    {
        if (emptyFolder)
            return {};
        if (!customFiles.isEmpty())
            return customFiles;
        if (uploading)
            return {QVariantMap{{"path", "file.txt"}, {"name", "file.txt"},
                                {"isDirectory", false}, {"isUploading", true},
                                {"isPinned", false}, {"size", 10}}};
        if (folderOnly)
            return {QVariantMap{{"path", "folder"}, {"name", "folder"},
                                {"isDirectory", true}, {"isPinned", true},
                                {"isExplicitlyPinned", true}}};
        return {QVariantMap{{"path", "file.txt"}, {"name", "file.txt"},
                            {"isDirectory", false}, {"isPinned", pinned},
                            {"isExplicitlyPinned", explicitPin}, {"size", 10},
                            {"contentType", "application/pdf"},
                            {"shareDirection", "shared-with-me"}}};
    }
signals:
    void changed();
    void filesChanged();
    void directoryChanged(const QString &path);
    void directoryRefreshFinished(QObject *requester, int sequence, bool success);
    void onlineReadyChanged();
    void authenticatedChanged();
    void listingRefreshRequested();
    void syncStatusNotificationRequested(const QString &message);
    void noticeNotificationRequested(const QString &message);
    void coverUploadRequested();
    void sharedReviewReady();
    void sharedSyncApplied();
};

class QmlWheelTests : public QObject
{
    Q_OBJECT

    QQuickItem *findVisualItem(QQuickItem *root, const QString &name)
    {
        if (root->objectName() == name)
            return root;
        for (QQuickItem *child : root->childItems()) {
            QQuickItem *found = findVisualItem(child, name);
            if (found)
                return found;
        }
        return nullptr;
    }

    void findVisualItems(QQuickItem *root, const QString &name, QList<QQuickItem *> *items)
    {
        if (root->objectName() == name)
            items->append(root);
        for (QQuickItem *child : root->childItems())
            findVisualItems(child, name, items);
    }

#ifndef NAVIGATION_TESTS_ONLY
    void verifyAppBarLayout(const QSize &size, bool online,
                            const QString &profileName = QStringLiteral("Alice Example"))
    {
        if (size.width() > 800 && QGuiApplication::platformName() == QStringLiteral("minimal"))
            QSKIP("The minimal platform cannot render the window to polish a resized layout");
        const QDir source = QFileInfo(QStringLiteral(WHEEL_FIXTURE_PATH)).dir();
        const QString url = QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/pages/FilesPage.qml"))).toString();
        ProgressClient client;
        client.profileName = profileName;
        client.online = online;
        client.quota = QVariantMap{{"used", 1610612736}, {"total", 4294967296LL},
                                   {"unlimited", false}};
        QQuickView view;
        view.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &client);
        view.setResizeMode(QQuickView::SizeRootObjectToView);
        view.resize(size);
        QQmlComponent *component = new QQmlComponent(view.engine(), &view);
        component->setData(QStringLiteral(
            "import QtQuick 2.0\n"
            "import Sailfish.Silica 1.0\n"
            "ApplicationWindow { initialPage: \"%1\" }\n").arg(url).toUtf8(),
            QUrl::fromLocalFile(source.absoluteFilePath(
                QStringLiteral("../../qml/pages/AppBarGeometryTest.qml"))));
        QObject *window = component->create(view.rootContext());
        QVERIFY2(window, qPrintable(component->errorString()));
        view.setContent(QUrl(), component, window);
        QQuickItem *bar = nullptr;
        QTRY_VERIFY((bar = findVisualItem(view.rootObject(), QStringLiteral("filesAppBar"))));
        QList<QQuickItem *> buttons;
        for (const QString &name : {QStringLiteral("storageAction"),
                                    QStringLiteral("uploadAction"),
                                    QStringLiteral("syncNowAction"),
                                    QStringLiteral("reconnectAction"),
                                    QStringLiteral("profileAction")}) {
            QQuickItem *button = findVisualItem(bar, name);
            QVERIFY(button);
            if (button->isVisible())
                buttons.append(button);
        }
        QTRY_VERIFY(buttons.last()->width() > 0);
        QTest::qWait(100);
        QQuickItem *storage = findVisualItem(bar, QStringLiteral("storageAction"));
        QVERIFY(storage);
        QQuickItem *profile = findVisualItem(bar, QStringLiteral("profileAction"));
        QVERIFY(profile);
        QQuickItem *profileLabel = findVisualItem(profile, QStringLiteral("profileLabel"));
        QVERIFY(profileLabel);
        QCOMPARE(profileLabel->property("text").toString(), client.profileName);
        const bool labelsVisible = profileLabel->isVisible();
        QCOMPARE(profile->property("context").toString(),
                 labelsVisible ? QString() : client.profileName);
        for (const QString &name : {QStringLiteral("uploadAction"),
                                    online ? QStringLiteral("syncNowAction")
                                           : QStringLiteral("reconnectAction")}) {
            QQuickItem *button = findVisualItem(bar, name);
            QVERIFY(button);
            QCOMPARE(button->property("context").toString().isEmpty(), labelsVisible);
        }
        QCOMPARE(storage->property("context").toString().isEmpty(), labelsVisible);
        QQuickItem *label = findVisualItem(storage, QStringLiteral("storageUsageLabel"));
        QQuickItem *icon = findVisualItem(storage, QStringLiteral("storageDiskIcon"));
        QQuickItem *track = findVisualItem(storage, QStringLiteral("storageProgressTrack"));
        QVERIFY(label);
        QVERIFY(icon);
        QVERIFY(track);
        const QRectF labelRect = label->mapRectToItem(storage, label->boundingRect());
        const QRectF iconRect = icon->mapRectToItem(storage, icon->boundingRect());
        QVERIFY(labelRect.left() >= 0);
        QVERIFY(labelRect.right() <= storage->width());
        QVERIFY(labelRect.top() >= 0);
        QVERIFY(labelRect.bottom() <= storage->height());
        QVERIFY(iconRect.left() >= 0);
        QVERIFY(iconRect.right() <= storage->width());
        QVERIFY(iconRect.top() >= 0);
        QVERIFY(iconRect.bottom() <= storage->height());
        QVERIFY2(label->width() >= label->implicitWidth(),
                 qPrintable(QStringLiteral("storage label width %1, implicit %2, button %3")
                            .arg(label->width()).arg(label->implicitWidth()).arg(storage->width())));
        if (track->isVisible()) {
            const QRectF trackRect = track->mapRectToItem(storage, track->boundingRect());
            QVERIFY(trackRect.left() >= 0);
            QVERIFY(trackRect.right() <= storage->width());
            QVERIFY(trackRect.top() >= 0);
            QVERIFY(trackRect.bottom() <= storage->height());
            QVERIFY(track->width() >= storage->width() * 0.7);
        }
        for (int i = 0; i < buttons.size(); ++i) {
            const QRectF first = buttons[i]->mapRectToItem(bar, buttons[i]->boundingRect());
            QVERIFY(first.left() >= 0);
            QVERIFY(first.right() <= bar->width());
            for (int j = i + 1; j < buttons.size(); ++j) {
                const QRectF second = buttons[j]->mapRectToItem(bar, buttons[j]->boundingRect());
                QVERIFY2(!first.intersects(second), qPrintable(QStringLiteral(
                    "%1 overlaps %2").arg(buttons[i]->objectName(), buttons[j]->objectName())));
            }
        }
    }
#endif

private slots:
#ifndef NAVIGATION_TESTS_ONLY
    void syncReviewTranslations()
    {
        QTranslator translator;
        const QFileInfo catalog(QStringLiteral(RUSSIAN_CATALOG_PATH));
        QVERIFY(translator.load(QLocale(QStringLiteral("ru_RU")),
                                QStringLiteral("nextaurocloud"),
                                QStringLiteral("_"), catalog.absolutePath()));
        QCOMPARE(translator.translate("SyncReviewPage", "Apply"),
                 QString::fromUtf8("Применить"));
        QCOMPARE(translator.translate("SyncReviewPage", "Create on server"),
                 QString::fromUtf8("Создать на сервере"));
        QCOMPARE(translator.translate("SyncReviewPage", "Delete from server"),
                 QString::fromUtf8("Удалить с сервера"));
        QCOMPARE(translator.translate("SyncReviewPage", "Conflict"),
                 QString::fromUtf8("Конфликт"));
    }

    void appBarRetryTranslation()
    {
        QTranslator translator;
        const QFileInfo catalog(QStringLiteral(RUSSIAN_CATALOG_PATH));
        QVERIFY(translator.load(QLocale(QStringLiteral("ru_RU")),
                                QStringLiteral("nextaurocloud"),
                                QStringLiteral("_"), catalog.absolutePath()));
        QCOMPARE(translator.translate("FilesPage", "Retry"),
                 QString::fromUtf8("Повторить"));
    }

    void russianCatalogLoads()
    {
        QTranslator translator;
        const QFileInfo catalog(QStringLiteral(RUSSIAN_CATALOG_PATH));
        QVERIFY(translator.load(QLocale(QStringLiteral("ru_RU")),
                                QStringLiteral("nextaurocloud"),
                                QStringLiteral("_"), catalog.absolutePath()));
        QCOMPARE(translator.translate("FileBrowserPanel", "Upload"),
                 QString::fromUtf8("Загрузить на сервер"));
        QCOMPARE(translator.translate("NextcloudClient", "The Downloads folder is unavailable."),
                 QString::fromUtf8("Папка загрузок недоступна."));
        QCOMPARE(translator.translate("FileBrowserPanel", "Deleted"),
                 QString::fromUtf8("Удалено"));
        QCOMPARE(translator.translate("LoginPage", "AuroOo"),
                 QString::fromUtf8("АвроОо"));
        QCOMPARE(translator.translate("FileBrowserPanel", "Retry connection"),
                 QString::fromUtf8("Повторить подключение"));
        QCOMPARE(translator.translate("FileBrowserPanel", "Always keep on device"),
                 QString::fromUtf8("Всегда хранить на устройстве"));
        QCOMPARE(translator.translate("FilesPage", "Files"),
                 QString::fromUtf8("Файлы"));
        QCOMPARE(translator.translate("FilesPage", "Account"),
                 QString::fromUtf8("Аккаунт"));
        QCOMPARE(translator.translate("FilesPage", "Sign out"),
                 QString::fromUtf8("Выйти"));
        QCOMPARE(translator.translate("FilesPage", "Storage information unavailable"),
                 QString::fromUtf8("Сведения о хранилище недоступны"));
        QCOMPARE(translator.translate("FilesPage", "%1/%2 GB used"),
                 QString::fromUtf8("%1/%2 ГБ занято"));
        QCOMPARE(translator.translate("FilesPage", "%1 GB used"),
                 QString::fromUtf8("%1 ГБ занято"));
        QCOMPARE(translator.translate("FilesPage", "Synchronization ready"),
                 QString::fromUtf8("Синхронизация готова"));
        QCOMPARE(translator.translate("FilesPage", "Synchronization"),
                 QString::fromUtf8("Синхронизация"));
        QCOMPARE(translator.translate("FilesPage", "Storage warning"),
                 QString::fromUtf8("Предупреждение хранилища"));
        QCOMPARE(translator.translate("FilesPage", "Error"),
                 QString::fromUtf8("Ошибка"));
        QCOMPARE(translator.translate("SyncReviewPage", "Download"),
                 QString::fromUtf8("Скачать"));
        QVERIFY(translator.translate("NextcloudClient",
                   "Could not restore sign-in: %1. Showing saved folders and offline files.")
                .contains(QStringLiteral("%1")));
    }

    void appBarShowsAppInformationAndActions()
    {
        const QString previousVersion = QCoreApplication::applicationVersion();
        QCoreApplication::setApplicationVersion(QStringLiteral("test-version"));
        ProgressClient client;
        QQuickView page;
        page.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &client);
        page.setResizeMode(QQuickView::SizeRootObjectToView);
        page.resize(800, 800);
        const QDir source = QFileInfo(QStringLiteral(WHEEL_FIXTURE_PATH)).dir();
        QQmlComponent *component = new QQmlComponent(page.engine(), &page);
        const QString url = QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/pages/FilesPage.qml"))).toString();
        component->setData(QStringLiteral(
            "import QtQuick 2.0\n"
            "import Sailfish.Silica 1.0\n"
            "ApplicationWindow { initialPage: \"%1\" }\n").arg(url).toUtf8(),
            QUrl::fromLocalFile(source.absoluteFilePath(
                QStringLiteral("../../qml/pages/AppBarInformationTest.qml"))));
        QObject *window = component->create(page.rootContext());
        QVERIFY2(window, qPrintable(component->errorString()));
        page.setContent(QUrl(), component, window);
        QQuickItem *appBar = findVisualItem(page.rootObject(), QStringLiteral("filesAppBar"));
        QVERIFY(appBar);
        QVERIFY(appBar->property("headerText").toString().isEmpty());
        QVERIFY(appBar->property("subHeaderText").toString().isEmpty());
        QQuickItem *pattern = findVisualItem(page.rootObject(),
                                             QStringLiteral("appBarBackgroundPattern"));
        QVERIFY(pattern);
        QQuickItem *storage = findVisualItem(appBar, QStringLiteral("storageAction"));
        QVERIFY(storage);
        QQuickItem *buttonRow = storage->parentItem();
        QVERIFY(buttonRow);
        QCOMPARE(pattern->parentItem(), buttonRow->parentItem());
        QVERIFY(pattern->z() < buttonRow->z());
        QQuickItem *tile = findVisualItem(pattern, QStringLiteral("cloudTile"));
        QVERIFY(tile);
        QTRY_COMPARE(tile->property("status").toInt(), 1);
        QTRY_VERIFY(pattern->height() > 0);
        QVERIFY(tile->implicitWidth() > 0);
        QVERIFY(tile->implicitHeight() > 0);
        const QRectF rendered = tile->mapRectToItem(tile->parentItem(),
            QRectF(0, 0, tile->implicitWidth(), tile->implicitHeight()));
        QVERIFY(qAbs(rendered.width() / rendered.height()
                     - tile->implicitWidth() / tile->implicitHeight()) < 0.001);
        QVERIFY(qAbs(rendered.height() - 2 * pattern->height()) < 0.01);
        QVERIFY(qAbs(rendered.center().y() - pattern->height() / 2) < 0.01);
        QCOMPARE(pattern->width(), pattern->parentItem()->width());
        QCOMPARE(pattern->height(), pattern->parentItem()->height());
        QVERIFY(findVisualItem(appBar, QStringLiteral("uploadAction")));
        QVERIFY(findVisualItem(appBar, QStringLiteral("syncNowAction")));
        QQuickItem *profile = findVisualItem(appBar, QStringLiteral("profileAction"));
        QVERIFY(profile);
        QQuickItem *filesRoot = findVisualItem(page.rootObject(), QStringLiteral("filesPage"));
        QQuickItem *upload = findVisualItem(appBar, QStringLiteral("uploadAction"));
        QVERIFY(filesRoot);
        QVERIFY(upload);
        appBar->setWidth(3000);
        QTRY_VERIFY(filesRoot->property("showAppBarLabels").toBool());
        QVERIFY(!upload->property("text").toString().isEmpty());
        appBar->setWidth(250);
        QTRY_VERIFY(!filesRoot->property("showAppBarLabels").toBool());
        QVERIFY(upload->property("text").toString().isEmpty());
        QVERIFY(!findVisualItem(profile, QStringLiteral("profileLabel"))->isVisible());
        QVERIFY(!findVisualItem(appBar, QStringLiteral("moreAction")));
        QQuickItem *avatar = findVisualItem(profile, QStringLiteral("profileAvatar"));
        QVERIFY(avatar);
        client.profileName = QStringLiteral("Alice Updated");
        client.avatarUrl = QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/icons/appbar-pattern.png")));
        emit client.changed();
        QCOMPARE(profile->property("displayName").toString(), client.profileName);
        QTRY_COMPARE(avatar->property("status").toInt(), 1);
        QObject *profilePopup = page.rootObject()->findChild<QObject *>(QStringLiteral("profilePopup"));
        QVERIFY(profilePopup);
        QCOMPARE(profilePopup->property("headerText").toString(), client.profileName);
        QSignalSpy opening(profilePopup, SIGNAL(aboutToShow()));
        QVERIFY(QMetaObject::invokeMethod(profile, "clicked", Qt::DirectConnection,
                                           Q_ARG(QQuickMouseEvent *, nullptr)));
        QTRY_COMPARE(opening.count(), 1);
        QObject *signOut = page.rootObject()->findChild<QObject *>(QStringLiteral("signOutAction"));
        QVERIFY(signOut);
        QCOMPARE(signOut->property("text").toString(), QStringLiteral("Sign out"));
        QVERIFY(signOut->property("enabled").toBool());
        client.fileOperation = true;
        emit client.changed();
        QVERIFY(!signOut->property("enabled").toBool());
        QCoreApplication::setApplicationVersion(previousVersion);
    }

    void appBarPortraitOnlineLayout() { verifyAppBarLayout(QSize(480, 800), true); }
    void appBarPortraitOfflineLayout() { verifyAppBarLayout(QSize(480, 800), false); }
    void appBarLandscapeOnlineLayout() { verifyAppBarLayout(QSize(1200, 800), true); }
    void appBarLandscapeOfflineLayout() { verifyAppBarLayout(QSize(1200, 800), false); }
    void appBarLongProfileNameLayout()
    {
        verifyAppBarLayout(QSize(1200, 800), true,
                           QStringLiteral("A very long profile name that should not overlap other actions"));
    }

    void appBarShowsConnectionAndSyncState()
    {
        ProgressClient client;
        client.online = false;
        client.busyValue = true;
        const QDir source = QFileInfo(QStringLiteral(WHEEL_FIXTURE_PATH)).dir();
        const QString url = QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/pages/FilesPage.qml"))).toString();
        QQuickView view;
        view.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &client);
        view.resize(480, 800);
        QQmlComponent *component = new QQmlComponent(view.engine(), &view);
        component->setData(QStringLiteral(
            "import QtQuick 2.0\n"
            "import Sailfish.Silica 1.0\n"
            "ApplicationWindow { initialPage: \"%1\" }\n").arg(url).toUtf8(),
            QUrl::fromLocalFile(source.absoluteFilePath(
                QStringLiteral("../../qml/pages/AppBarStatusTest.qml"))));
        QObject *window = component->create(view.rootContext());
        QVERIFY2(window, qPrintable(component->errorString()));
        view.setContent(QUrl(), component, window);
        QQuickItem *bar = nullptr;
        QTRY_VERIFY((bar = findVisualItem(view.rootObject(), QStringLiteral("filesAppBar"))));
        QQuickItem *sync = findVisualItem(bar, QStringLiteral("syncNowAction"));
        QQuickItem *reconnect = findVisualItem(bar, QStringLiteral("reconnectAction"));
        QVERIFY(sync);
        QVERIFY(reconnect);
        QQuickItem *syncDot = findVisualItem(sync, QStringLiteral("syncStatusIndicator"));
        QQuickItem *reconnectDot = findVisualItem(reconnect, QStringLiteral("reconnectStatusIndicator"));
        QVERIFY(syncDot);
        QVERIFY(reconnectDot);
        QVERIFY(sync->isVisible());
        QVERIFY(!sync->property("enabled").toBool());
        QVERIFY(!reconnect->isVisible());
        QCOMPARE(syncDot->property("color").value<QColor>(), QColor(QStringLiteral("#ffcc00")));
        client.online = true;
        client.busyValue = false;
        emit client.changed();
        for (QQuickItem *dot : {syncDot, reconnectDot}) {
            QTRY_COMPARE(dot->y(), qreal(0));
            QTRY_COMPARE(dot->x() + dot->width(), dot->parentItem()->width());
            QQmlExpression borderWidth(QQmlEngine::contextForObject(dot), dot,
                                       QStringLiteral("border.width"));
            QCOMPARE(borderWidth.evaluate().toInt(), 0);
            QVERIFY(!borderWidth.hasError());
        }
        QCOMPARE(syncDot->property("color").value<QColor>(), QColor(QStringLiteral("#35c759")));
        client.online = false;
        client.busyValue = true;
        client.notice = QStringLiteral("Saved folders are available offline");
        client.syncStatusValue = QStringLiteral("Synchronization in progress");
        emit client.changed();
        QVERIFY(sync->isVisible());
        QVERIFY(!sync->property("enabled").toBool());
        QVERIFY(!reconnect->isVisible());
        QCOMPARE(syncDot->property("color").value<QColor>(), QColor(QStringLiteral("#ffcc00")));
        client.busyValue = false;
        emit client.changed();
        QVERIFY(!sync->isVisible());
        QVERIFY(reconnect->isVisible());
        QVERIFY(reconnect->property("enabled").toBool());
        QCOMPARE(reconnect->property("context").toString(), QStringLiteral("Retry connection"));
        QCOMPARE(reconnectDot->property("color").value<QColor>(), QColor(QStringLiteral("#ff453a")));
        client.online = true;
        client.active = true;
        emit client.changed();
        QVERIFY(sync->isVisible());
        QVERIFY(!reconnect->isVisible());
        QCOMPARE(syncDot->property("color").value<QColor>(), QColor(QStringLiteral("#ffcc00")));
        client.active = false;
        client.failed = true;
        emit client.changed();
        QCOMPARE(syncDot->property("color").value<QColor>(), QColor(QStringLiteral("#ff453a")));
        client.failed = false;
        client.sharedSyncErrorValue = QStringLiteral("Background check failed");
        emit client.changed();
        QCOMPARE(syncDot->property("color").value<QColor>(), QColor(QStringLiteral("#ff453a")));
        QCOMPARE(sync->property("context").toString(), QStringLiteral("Sync now"));
        client.sharedSyncErrorValue.clear();
        client.reviewRequired = true;
        emit client.changed();
        QCOMPARE(syncDot->property("color").value<QColor>(), QColor(QStringLiteral("#ffcc00")));
        QCOMPARE(sync->property("context").toString(), QStringLiteral("Sync now"));
        client.reviewRequired = false;
        emit client.changed();
        QCOMPARE(syncDot->property("color").value<QColor>(), QColor(QStringLiteral("#35c759")));
    }

    void loadApplicationComponents()
    {
        QQmlEngine engine;
        const QString root = QStringLiteral(WHEEL_FIXTURE_PATH);
        const QDir source = QFileInfo(root).dir();
        const QStringList paths = {
            QStringLiteral("../../qml/NextcloudFiles.qml"),
            QStringLiteral("../../qml/pages/LoginPage.qml"),
            QStringLiteral("../../qml/pages/FilesPage.qml"),
            QStringLiteral("../../qml/pages/SyncReviewPage.qml"),
            QStringLiteral("../../qml/pages/FileBrowserPanel.qml"),
            QStringLiteral("../../qml/pages/UploadPicker.qml"),
            QStringLiteral("../../qml/covers/CoverPage.qml")
        };
        for (const QString &path : paths) {
            QQmlComponent component(&engine,
                                    QUrl::fromLocalFile(source.absoluteFilePath(path)));
            QVERIFY2(component.isReady(),
                     qPrintable(component.errorString()));
        }
    }

    void scrollAndClickThrough()
    {
        QQuickView view;
        view.setSource(QUrl::fromLocalFile(QStringLiteral(WHEEL_FIXTURE_PATH)));
        QVERIFY2(view.status() == QQuickView::Ready, qPrintable(view.errors().isEmpty()
                 ? QString() : view.errors().first().toString()));
        QQuickItem *flickable = view.rootObject();
        QVERIFY(flickable);

        const auto wheel = [&view](int delta) {
            QWheelEvent event(QPointF(100, 100), delta, Qt::NoButton,
                              Qt::NoModifier);
            QCoreApplication::sendEvent(&view, &event);
        };
        wheel(-120);
        QVERIFY(flickable->property("contentY").toReal() > 0);
        flickable->setProperty("contentY", 800);
        wheel(-120);
        QCOMPARE(flickable->property("contentY").toReal(), 800.0);
        wheel(120);
        QVERIFY(flickable->property("contentY").toReal() < 800);
        flickable->setProperty("contentY", 0);
        wheel(120);
        QCOMPARE(flickable->property("contentY").toReal(), 0.0);

        QTest::mouseClick(&view, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
        QTest::mouseClick(&view, Qt::RightButton, Qt::NoModifier, QPoint(100, 100));
        QCOMPARE(flickable->property("clicks").toInt(), 1);
        QCOMPARE(flickable->property("rightClicks").toInt(), 1);
    }

    void progressShowsOnRowsAndCover()
    {
        ProgressClient client;
        client.recent = {QVariantMap{{"path", "file.txt"}, {"name", "file.txt"}},
                         QVariantMap{{"path", "other.txt"}, {"name", "other.txt"}}};
        const QDir source = QFileInfo(QStringLiteral(WHEEL_FIXTURE_PATH)).dir();
        QQuickView panel;
        panel.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &client);
        panel.setResizeMode(QQuickView::SizeRootObjectToView);
        panel.resize(600, 1600);
        panel.setSource(QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/pages/FileBrowserPanel.qml"))));
        QVERIFY2(panel.status() == QQuickView::Ready, qPrintable(panel.errors().isEmpty()
                 ? QString() : panel.errors().first().toString()));
        QQuickItem *fileBar = nullptr;
        QTRY_VERIFY((fileBar = findVisualItem(panel.rootObject(),
            QStringLiteral("downloadProgress:file.txt"))));
        QQuickItem *fileIcon = findVisualItem(panel.rootObject(),
            QStringLiteral("fileTypeIcon:file.txt"));
        QVERIFY(fileIcon);
        QVERIFY(fileIcon->property("source").toUrl().toString().endsWith(
            QStringLiteral("icon-m-file-pdf")));
        QQuickItem *shareIndicator = findVisualItem(panel.rootObject(),
            QStringLiteral("shareIndicator:file.txt"));
        QVERIFY(shareIndicator);
        QVERIFY(shareIndicator->isVisible());
        QCOMPARE(shareIndicator->property("text").toString(),
                 QStringLiteral("↓ Shared with me"));
        QVERIFY(!fileBar->isVisible());
        client.progress.insert(QStringLiteral("file.txt"), 0.5);
        client.active = true;
        emit client.changed();
        QTRY_VERIFY(fileBar->isVisible());
        QCOMPARE(fileBar->property("value").toDouble(), 0.5);
        ProgressClient folderClient;
        folderClient.folderOnly = true;
        folderClient.active = true;
        QQuickView folderPanel;
        folderPanel.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &folderClient);
        folderPanel.setResizeMode(QQuickView::SizeRootObjectToView);
        folderPanel.resize(600, 800);
        folderPanel.setSource(QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/pages/FileBrowserPanel.qml"))));
        QVERIFY2(folderPanel.status() == QQuickView::Ready, qPrintable(folderPanel.errors().isEmpty()
                 ? QString() : folderPanel.errors().first().toString()));
        QQuickItem *folderBar = nullptr;
        QTRY_VERIFY((folderBar = findVisualItem(folderPanel.rootObject(),
            QStringLiteral("downloadProgress:folder"))));
        QQuickItem *folderIcon = findVisualItem(folderPanel.rootObject(),
            QStringLiteral("fileTypeIcon:folder"));
        QVERIFY(folderIcon);
        QVERIFY(folderIcon->property("source").toUrl().toString().endsWith(
            QStringLiteral("icon-m-file-folder")));
        QVERIFY(folderBar->isVisible());
        QVERIFY(folderBar->property("indeterminate").toBool());

        QQuickView cover;
        cover.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &client);
        cover.setResizeMode(QQuickView::SizeRootObjectToView);
        cover.resize(300, 400);
        cover.setSource(QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/covers/CoverPage.qml"))));
        QVERIFY2(cover.status() == QQuickView::Ready, qPrintable(cover.errors().isEmpty()
                 ? QString() : cover.errors().first().toString()));
        QQmlExpression textSize(qmlContext(cover.rootObject()), cover.rootObject(),
                                QStringLiteral("Math.round(Theme.fontSizeExtraSmall * 0.6)"));
        const int expectedSize = textSize.evaluate().toInt();
        QVERIFY2(!textSize.hasError(), qPrintable(textSize.error().toString()));
        QVERIFY(expectedSize > 0);
        QQuickItem *fileName = nullptr;
        QTRY_VERIFY((fileName = findVisualItem(cover.rootObject(),
            QStringLiteral("coverFileName:file.txt"))));
        QQuickItem *emptyMessage = findVisualItem(cover.rootObject(),
            QStringLiteral("coverEmptyMessage"));
        QVERIFY(emptyMessage);
        QCOMPARE(fileName->property("font").value<QFont>().family(), QStringLiteral("monospace"));
        QCOMPARE(emptyMessage->property("font").value<QFont>().family(), QStringLiteral("monospace"));
        QCOMPARE(fileName->property("font").value<QFont>().pixelSize(), expectedSize);
        QCOMPARE(emptyMessage->property("font").value<QFont>().pixelSize(), expectedSize);
        QVERIFY(!cover.rootObject()->findChild<QObject *>(QStringLiteral("syncActions")));
        QVERIFY(!cover.rootObject()->findChild<QObject *>(QStringLiteral("syncAction")));
        QObject *coverAction = cover.rootObject()->property("uploadAction").value<QObject *>();
        QVERIFY(coverAction);
        QVERIFY(QMetaObject::invokeMethod(coverAction, "triggered"));
        QCOMPARE(client.coverRequests, 1);
        client.authenticatedValue = false;
        emit client.changed();
        QObject *uploadActions =
            cover.rootObject()->findChild<QObject *>(QStringLiteral("uploadCoverActions"));
        QVERIFY(uploadActions);
        QTRY_VERIFY(!uploadActions->property("enabled").toBool());
        client.authenticatedValue = true;
        emit client.changed();
        QQuickItem *coverBar = nullptr;
        QQuickItem *otherBar = nullptr;
        QTRY_VERIFY((coverBar = findVisualItem(cover.rootObject(),
            QStringLiteral("coverDownloadProgress:file.txt"))));
        QTRY_VERIFY((otherBar = findVisualItem(cover.rootObject(),
            QStringLiteral("coverDownloadProgress:other.txt"))));
        QVERIFY(coverBar->isVisible());
        QCOMPARE(coverBar->property("value").toDouble(), 0.5);
        QQuickItem *coverFill = findVisualItem(cover.rootObject(),
            QStringLiteral("coverDownloadFill:file.txt"));
        QVERIFY(coverFill);
        QCOMPARE(coverFill->width(), coverBar->width() * 0.5);
        QVERIFY(!otherBar->isVisible());
        client.progress.insert(QStringLiteral("file.txt"), -1.0);
        emit client.changed();
        QTRY_VERIFY(fileBar->property("indeterminate").toBool());
        QTRY_VERIFY(coverBar->property("indeterminate").toBool());
        QVERIFY(!coverFill->isVisible());
        client.progress.insert(QStringLiteral("file.txt"), 0.75);
        emit client.changed();
        QTRY_VERIFY(coverFill->isVisible());
        QCOMPARE(coverFill->x(), 0.0);
        QCOMPARE(coverFill->width(), coverBar->width() * 0.75);
        client.progress.clear();
        client.active = false;
        emit client.changed();
        folderClient.active = false;
        emit folderClient.changed();
        QTRY_VERIFY(!fileBar->isVisible());
        QTRY_VERIFY(!coverBar->isVisible());
        QVERIFY(!folderBar->isVisible());
        client.backgroundActive = true;
        client.backgroundProgress.insert(QStringLiteral("other.txt"), 0.25);
        emit client.changed();
        QTRY_VERIFY(otherBar->isVisible());
        QCOMPARE(otherBar->property("value").toDouble(), 0.25);
        client.backgroundProgress.clear();
        emit client.changed();
        QTRY_VERIFY(!otherBar->isVisible());
        folderClient.backgroundActive = true;
        emit folderClient.changed();
        QTRY_VERIFY(folderBar->isVisible());
        folderClient.backgroundActive = false;
        folderClient.failed = true;
        emit folderClient.changed();
        QTRY_VERIFY(!folderBar->isVisible());
        client.error = QStringLiteral("failed");
        emit client.changed();
        client.error.clear();
        client.backgroundActive = false;
        client.synced = false;
        emit client.changed();
        client.connected = false;
        emit client.changed();
        client.failed = true;
        emit client.changed();
    }

    void fileIconsFitNarrowAndWidePanels()
    {
        ProgressClient client;
        client.customFiles = {
            QVariantMap{{"path", "folder"}, {"name", "a long folder name"},
                        {"isDirectory", true}, {"isPinned", false}},
            QVariantMap{{"path", "document.pdf"}, {"name", "a long document name.pdf"},
                        {"isDirectory", false}, {"isPinned", false}, {"size", 10},
                        {"contentType", "application/pdf"}},
            QVariantMap{{"path", "image.png"}, {"name", "image.png"},
                        {"isDirectory", false}, {"isPinned", false}, {"size", 10},
                        {"contentType", "image/png"}}
        };
        QQuickView panel;
        panel.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &client);
        panel.setResizeMode(QQuickView::SizeRootObjectToView);
        panel.resize(320, 1000);
        const QDir source = QFileInfo(QStringLiteral(WHEEL_FIXTURE_PATH)).dir();
        panel.setSource(QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/pages/FileBrowserPanel.qml"))));
        QVERIFY2(panel.status() == QQuickView::Ready, qPrintable(panel.errors().isEmpty()
                 ? QString() : panel.errors().first().toString()));
        QQuickItem *root = panel.rootObject();
        QVERIFY(root);
        QQmlExpression medium(QQmlEngine::contextForObject(root), root,
                              QStringLiteral("Theme.iconSizeMedium"));
        QQmlExpression small(QQmlEngine::contextForObject(root), root,
                             QStringLiteral("Theme.iconSizeSmall"));
        const qreal mediumSize = medium.evaluate().toReal();
        QVERIFY(mediumSize > small.evaluate().toReal());
        root->setProperty("openChildPath", QStringLiteral("folder"));
        const QVariantList entries = client.customFiles;
        const QStringList icons = {QStringLiteral("icon-m-file-folder"),
                                   QStringLiteral("icon-m-file-pdf"),
                                   QStringLiteral("icon-m-file-image")};
        for (int i = 0; i < entries.size(); ++i) {
            client.customFiles = {entries.at(i)};
            emit client.filesChanged();
            const QString path = entries.at(i).toMap().value(QStringLiteral("path")).toString();
            for (int panelWidth : {320, 600}) {
                panel.resize(panelWidth, 1000);
                QQuickItem *row = nullptr;
                QTRY_VERIFY((row = findVisualItem(root, QStringLiteral("fileItem:") + path)));
                QQuickItem *icon = findVisualItem(row, QStringLiteral("fileTypeIcon:") + path);
                QQuickItem *background = findVisualItem(row, QStringLiteral("fileIconBackground:") + path);
                QQuickItem *label = findVisualItem(row, QStringLiteral("filenameLabel:") + path);
                QVERIFY(icon);
                QVERIFY(background);
                QVERIFY(label);
                QCOMPARE(icon->width(), mediumSize);
                QCOMPARE(icon->height(), mediumSize);
                QVERIFY(icon->property("source").toUrl().toString().endsWith(icons.at(i)));
                QVERIFY(background->mapToItem(row, QPointF(background->width(), 0)).x()
                        < label->mapToItem(row, QPointF(0, 0)).x());
                QVERIFY(label->width() > mediumSize);
                QVERIFY(label->mapToItem(row, QPointF(label->width(), 0)).x() <= row->width());
                QVERIFY(row->property("contentHeight").toReal() >= background->height());
                if (path == QStringLiteral("folder"))
                    QVERIFY(icon->property("highlighted").toBool());
                if (path == QStringLiteral("document.pdf") && panelWidth == 320) {
                    QVERIFY(QMetaObject::invokeMethod(row, "beginRename"));
                    QQuickItem *field = findVisualItem(row, QStringLiteral("inlineRename:") + path);
                    QQuickItem *button = findVisualItem(row, QStringLiteral("applyRename:") + path);
                    QVERIFY(field);
                    QVERIFY(button);
                    QVERIFY(field->width() > 0);
                    QVERIFY(field->mapToItem(row, QPointF(field->width(), 0)).x()
                            <= button->mapToItem(row, QPointF(0, 0)).x());
                    row->setProperty("editingName", false);
                }
            }
        }
    }

    void offlineActionRemainsAvailableDuringSync()
    {
        ProgressClient client;
        client.active = true;
        client.backgroundActive = true;
        const QDir source = QFileInfo(QStringLiteral(WHEEL_FIXTURE_PATH)).dir();
        QQuickView panel;
        panel.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &client);
        panel.setResizeMode(QQuickView::SizeRootObjectToView);
        panel.resize(600, 800);
        panel.setSource(QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/pages/FileBrowserPanel.qml"))));
        QVERIFY2(panel.status() == QQuickView::Ready, qPrintable(panel.errors().isEmpty()
                 ? QString() : panel.errors().first().toString()));
        QQuickItem *row = nullptr;
        QTRY_VERIFY((row = findVisualItem(panel.rootObject(), QStringLiteral("fileItem:file.txt"))));
        QQmlComponent *menuComponent = qobject_cast<QQmlComponent *>(
            row->property("menu").value<QObject *>());
        QVERIFY(menuComponent);
        QScopedPointer<QObject> menu(menuComponent->create(menuComponent->creationContext()));
        QVERIFY2(menu, qPrintable(menuComponent->errorString()));
        QObject *action = menu->findChild<QObject *>(QStringLiteral("offlineAction"));
        QVERIFY(action);
        QCOMPARE(action->property("text").toString(), QStringLiteral("Always keep on device"));
        QVERIFY(action->property("enabled").toBool());
        QObject *renameAction = menu->findChild<QObject *>(QStringLiteral("renameAction"));
        QObject *deleteAction = menu->findChild<QObject *>(QStringLiteral("deleteAction"));
        QVERIFY(renameAction);
        QVERIFY(deleteAction);
        QCOMPARE(renameAction->property("text").toString(), QStringLiteral("Rename"));
        QCOMPARE(deleteAction->property("text").toString(), QStringLiteral("Delete"));
        QVERIFY(!renameAction->property("enabled").toBool());
        QVERIFY(!deleteAction->property("enabled").toBool());

        client.pinned = true;
        client.explicitPin = true;
        emit client.filesChanged();
        QTRY_VERIFY((row = findVisualItem(panel.rootObject(), QStringLiteral("fileItem:file.txt"))));
        menuComponent = qobject_cast<QQmlComponent *>(row->property("menu").value<QObject *>());
        QVERIFY(menuComponent);
        menu.reset(menuComponent->create(menuComponent->creationContext()));
        QVERIFY(menu);
        action = menu->findChild<QObject *>(QStringLiteral("offlineAction"));
        QVERIFY(action);
        QCOMPARE(action->property("text").toString(), QStringLiteral("Stop syncing to device"));
        QVERIFY(action->property("enabled").toBool());

        client.explicitPin = false;
        emit client.filesChanged();
        QTRY_VERIFY((row = findVisualItem(panel.rootObject(), QStringLiteral("fileItem:file.txt"))));
        menuComponent = qobject_cast<QQmlComponent *>(row->property("menu").value<QObject *>());
        QVERIFY(menuComponent);
        menu.reset(menuComponent->create(menuComponent->creationContext()));
        QVERIFY(menu);
        action = menu->findChild<QObject *>(QStringLiteral("offlineAction"));
        QVERIFY(action);
        QCOMPARE(action->property("text").toString(), QStringLiteral("Saved by a parent folder"));
        QVERIFY(!action->property("enabled").toBool());
    }

    void appBarShowsSeparateStorageUsage()
    {
        ProgressClient client;
        client.lastSyncValue = QStringLiteral("2025-04-03T12:34:56Z");
        QQuickView page;
        page.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &client);
        page.setResizeMode(QQuickView::SizeRootObjectToView);
        page.resize(800, 800);
        const QDir source = QFileInfo(QStringLiteral(WHEEL_FIXTURE_PATH)).dir();
        QQmlComponent *component = new QQmlComponent(page.engine(), &page);
        const QString url = QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/pages/FilesPage.qml"))).toString();
        component->setData(QStringLiteral(
            "import QtQuick 2.0\n"
            "import Sailfish.Silica 1.0\n"
            "ApplicationWindow { initialPage: \"%1\" }\n").arg(url).toUtf8(),
            QUrl::fromLocalFile(source.absoluteFilePath(
                QStringLiteral("../../qml/pages/AppBarQuotaTest.qml"))));
        QObject *window = component->create(page.rootContext());
        QVERIFY2(window, qPrintable(component->errorString()));
        page.setContent(QUrl(), component, window);
        QQuickItem *bar = findVisualItem(page.rootObject(), QStringLiteral("filesAppBar"));
        QVERIFY(bar);
        bar->setWidth(3000);
        QObject *syncAction = page.rootObject()->findChild<QObject *>(
            QStringLiteral("syncNowAction"));
        QVERIFY(syncAction);
        QVERIFY(syncAction->property("context").toString().isEmpty());
        QQuickItem *storage = findVisualItem(page.rootObject(), QStringLiteral("storageAction"));
        QVERIFY(storage);
        QQuickItem *label = findVisualItem(storage, QStringLiteral("storageUsageLabel"));
        QQuickItem *disk = findVisualItem(storage, QStringLiteral("storageDiskIcon"));
        QVERIFY(label);
        QVERIFY(disk);
        QQuickItem *track = findVisualItem(storage, QStringLiteral("storageProgressTrack"));
        QQuickItem *fill = findVisualItem(storage, QStringLiteral("storageProgressFill"));
        QVERIFY(track);
        QVERIFY(fill);
        QVERIFY(!track->isVisible());
        QVERIFY(storage->property("context").toString().isEmpty());
        QCOMPARE(label->property("text").toString(), QStringLiteral("—"));
        client.quota = QVariantMap{{"used", 1610612736}, {"total", 4294967296LL},
                                   {"available", 2684354560LL},
                                   {"unlimited", false}};
        emit client.changed();
        QVERIFY(storage->property("context").toString().isEmpty());
        QCOMPARE(label->property("text").toString(), QStringLiteral("1.5/4.0 GB used"));
        QVERIFY(!track->isVisible());
        client.quota = QVariantMap{{"used", 1024}, {"unlimited", true}};
        emit client.changed();
        QVERIFY(storage->property("context").toString().isEmpty());
        QCOMPARE(label->property("text").toString(), QStringLiteral("0.0 GB used"));
        QVERIFY(!storage->property("hasLimit").toBool());
        client.quota = QVariantMap{{"used", 5}, {"total", 0}, {"available", 0},
                                   {"unlimited", false}};
        emit client.changed();
        QCOMPARE(label->property("text").toString(), QStringLiteral("0.0 GB used"));
        client.quota = QVariantMap{{"used", 5368709120LL}, {"total", 4294967296LL},
                                   {"available", 0},
                                   {"unlimited", false}};
        emit client.changed();
        QCOMPARE(label->property("text").toString(), QStringLiteral("5.0/4.0 GB used"));
        QCOMPARE(storage->property("fraction").toReal(), 1.0);

        bar->setWidth(250);
        QQuickItem *narrowStorage = findVisualItem(page.rootObject(),
                                                   QStringLiteral("storageAction"));
        QVERIFY(narrowStorage);
        QQuickItem *narrowLabel = findVisualItem(narrowStorage,
                                                 QStringLiteral("storageUsageLabel"));
        QQuickItem *narrowTrack = findVisualItem(narrowStorage,
                                                 QStringLiteral("storageProgressTrack"));
        QVERIFY(narrowLabel);
        QVERIFY(narrowTrack);
        QTRY_COMPARE(narrowLabel->property("text").toString(), QStringLiteral("100%"));
        QVERIFY(narrowTrack->isVisible());
        QCOMPARE(narrowStorage->property("context").toString(),
                 QStringLiteral("5.0/4.0 GB used"));
    }

    void fileBrowserPageShowsItsInitialList()
    {
        ProgressClient client;
        client.online = false;
        client.notice = QStringLiteral("Saved folders are available offline");
        client.syncStatusValue = QStringLiteral("Synchronization completed");
        client.storageWarningValue = QStringLiteral("Secure storage warning");
        client.error = QStringLiteral("Connection error");
        QQuickView view;
        view.setResizeMode(QQuickView::SizeRootObjectToView);
        view.resize(800, 1000);
        view.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &client);
        const QDir source = QFileInfo(QStringLiteral(WHEEL_FIXTURE_PATH)).dir();
        QQmlComponent *component = new QQmlComponent(view.engine(), &view);
        const QString pageUrl = QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/pages/FilesPage.qml"))).toString();
        component->setData(QStringLiteral(
            "import QtQuick 2.0\n"
            "import Sailfish.Silica 1.0\n"
            "ApplicationWindow { initialPage: \"%1\" }\n").arg(pageUrl).toUtf8(),
            QUrl::fromLocalFile(source.absoluteFilePath(
                QStringLiteral("../../qml/pages/FilesPageTest.qml"))));
        QObject *window = component->create(view.rootContext());
        QVERIFY2(window, qPrintable(component->errorString()));
        view.setContent(QUrl(), component, window);
        QQuickItem *windowRoot = qobject_cast<QQuickItem *>(window);
        QVERIFY(windowRoot);
        QQuickItem *appBar = nullptr;
        QTRY_VERIFY((appBar = findVisualItem(windowRoot, QStringLiteral("filesAppBar"))));
        QQuickItem *root = appBar->parentItem();
        QVERIFY(root);

        QQuickItem *splitView = nullptr;
        QTRY_VERIFY((splitView = findVisualItem(root,
            QStringLiteral("fileBrowserSplitView"))));
        QQuickItem *syncNotification = findVisualItem(root,
            QStringLiteral("syncStatusNotification"));
        QVERIFY(!findVisualItem(root, QStringLiteral("sessionNoticeNotification")));
        QQuickItem *storageNotification = findVisualItem(root,
            QStringLiteral("storageWarningNotification"));
        QQuickItem *errorNotification = findVisualItem(root,
            QStringLiteral("errorNotification"));
        QVERIFY(syncNotification);
        QVERIFY(storageNotification);
        QVERIFY(errorNotification);
        QCOMPARE(syncNotification->property("text").toString(), QString());
        QCOMPARE(storageNotification->property("text").toString(),
                 QStringLiteral("Secure storage warning"));
        QCOMPARE(errorNotification->property("text").toString(),
                 QStringLiteral("Connection error"));
        QCOMPARE(appBar->y(), qreal(0));
        QCOMPARE(splitView->parentItem(), root);
        QTRY_VERIFY(splitView->height() > 0);
        QCOMPARE(splitView->property("count").toInt(), 1);

        QQuickItem *panel = nullptr;
        QTRY_VERIFY((panel = findVisualItem(root,
            QStringLiteral("fileBrowserPanel"))));

        QQuickItem *fileList = findVisualItem(root,
            QStringLiteral("fileList"));
        QVERIFY(fileList);
        QVERIFY(splitView->y() >= appBar->y() + appBar->height());

        QQuickItem *fileRow = nullptr;
        QTRY_VERIFY((fileRow = findVisualItem(root,
            QStringLiteral("fileItem:file.txt"))));

        QQuickItem *reconnect = findVisualItem(appBar, QStringLiteral("reconnectAction"));
        QVERIFY(reconnect);
        QVERIFY(reconnect->isVisible());
        QVERIFY(reconnect->property("enabled").toBool());
        QCOMPARE(reconnect->property("context").toString(),
                 reconnect->property("text").toString().isEmpty()
                     ? QStringLiteral("Retry connection") : QString());
        QVERIFY(appBar->property("headerText").toString().isEmpty());
        client.online = true;
        client.notice.clear();
        emit client.changed();
        QVERIFY(!reconnect->isVisible());
        QQuickItem *syncAction = findVisualItem(appBar, QStringLiteral("syncNowAction"));
        QVERIFY(syncAction);
        QVERIFY(syncAction->isVisible());
        QQuickItem *uploadAction = findVisualItem(appBar, QStringLiteral("uploadAction"));
        QVERIFY(uploadAction);
        QVERIFY(uploadAction->property("enabled").toBool());
        QVERIFY(QMetaObject::invokeMethod(panel, "folderActivated",
                    Q_ARG(QString, QStringLiteral("folder")),
                    Q_ARG(QString, QString())));
        QTRY_COMPARE(splitView->property("count").toInt(), 2);
        QCOMPARE(root->property("activePath").toString(), QStringLiteral("folder"));
        QVERIFY(appBar->property("headerText").toString().isEmpty());
        QCOMPARE(client.lastDirectory, QStringLiteral("folder"));
        client.loadedPaths.clear();
        const int quotaRequests = client.quotaRequests;
        emit client.listingRefreshRequested();
        QCOMPARE(client.quotaRequests, quotaRequests + 1);
        QCOMPARE(client.loadedPaths.size(), 2);
        QVERIFY(client.loadedPaths.contains(QString()));
        QVERIFY(client.loadedPaths.contains(QStringLiteral("folder")));
        QVERIFY(QMetaObject::invokeMethod(panel, "panelActivated",
                    Q_ARG(QString, QString())));
        QCOMPARE(root->property("activePath").toString(), QString());
        QVERIFY(appBar->property("headerText").toString().isEmpty());
    }

    void folderAndReviewPanelWidths()
    {
        ProgressClient client;
        client.sharedChanges = {
            QVariantMap{{"path", "new.txt"}, {"action", "create-placeholder"}}
        };
        const QDir source = QFileInfo(QStringLiteral(WHEEL_FIXTURE_PATH)).dir();
        const QString url = QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/pages/FilesPage.qml"))).toString();
        QQuickView view;
        view.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &client);
        view.setResizeMode(QQuickView::SizeRootObjectToView);
        view.resize(800, 600);
        QQmlComponent *component = new QQmlComponent(view.engine(), &view);
        component->setData(QStringLiteral(
            "import QtQuick 2.0\n"
            "import Sailfish.Silica 1.0\n"
            "ApplicationWindow { initialPage: \"%1\" }\n").arg(url).toUtf8(),
            QUrl::fromLocalFile(source.absoluteFilePath(
                QStringLiteral("../../qml/pages/SplitWidthsTest.qml"))));
        QObject *window = component->create(view.rootContext());
        QVERIFY2(window, qPrintable(component->errorString()));
        view.setContent(QUrl(), component, window);
        const bool canCheckGeometry = QGuiApplication::platformName() != QStringLiteral("minimal");
        if (canCheckGeometry)
            view.show();
        QQuickItem *page = nullptr;
        QTRY_VERIFY((page = findVisualItem(view.rootObject(), QStringLiteral("filesPage"))));
        page->setProperty("orientation", int(Qt::LandscapeOrientation));
        QQuickItem *split = findVisualItem(page, QStringLiteral("fileBrowserSplitView"));
        QQuickItem *first = findVisualItem(page, QStringLiteral("fileBrowserPanel"));
        QVERIFY(split);
        QVERIFY(first);
        QVERIFY(QMetaObject::invokeMethod(first, "folderActivated",
                    Q_ARG(QString, QStringLiteral("folder")), Q_ARG(QString, QString())));
        QTRY_COMPARE(split->property("count").toInt(), 2);
        auto evaluate = [page](const QString &expression) {
            QQmlExpression expr(QQmlEngine::contextForObject(page), page, expression);
            const QVariant result = expr.evaluate();
            if (expr.hasError())
                qWarning() << expr.error();
            return result;
        };
        QCOMPARE(evaluate(QStringLiteral("splitView.get(0).SplitView.columnSpan")).toInt(), 6);
        QCOMPARE(evaluate(QStringLiteral("splitView.get(1).SplitView.columnSpan")).toInt(), 6);
        QQuickItem *second = qobject_cast<QQuickItem *>(
            evaluate(QStringLiteral("splitView.get(1)")).value<QObject *>());
        QVERIFY(second);
        if (canCheckGeometry) {
            QTRY_VERIFY(first->width() > 0 && second->width() > 0);
            QTRY_VERIFY(qAbs(first->width() - second->width()) < 2);
        }

        emit client.sharedReviewReady();
        QTRY_COMPARE(split->property("count").toInt(), 3);
        QCOMPARE(evaluate(QStringLiteral("splitView.get(1).SplitView.columnSpan")).toInt(), 8);
        QCOMPARE(evaluate(QStringLiteral("splitView.get(2).SplitView.columnSpan")).toInt(), 4);
        QQuickItem *review = findVisualItem(page, QStringLiteral("syncReviewPane"));
        QVERIFY(review);
        if (canCheckGeometry)
            QTRY_VERIFY(qAbs(review->width() / split->width() - 1.0 / 3.0) < 0.02);
        emit client.sharedSyncApplied();
        QTRY_COMPARE(split->property("count").toInt(), 2);
        QTRY_COMPARE(evaluate(QStringLiteral("splitView.get(1).SplitView.columnSpan")).toInt(), 6);
        if (canCheckGeometry)
            QTRY_VERIFY(qAbs(first->width() - second->width()) < 2);

        emit client.sharedReviewReady();
        QTRY_COMPARE(split->property("count").toInt(), 3);
        QCOMPARE(evaluate(QStringLiteral("splitView.get(1).SplitView.columnSpan")).toInt(), 8);
        evaluate(QStringLiteral("splitView.pop(splitView.get(1), SplitView.Immediate)"));
        QTRY_COMPARE(split->property("count").toInt(), 2);
        QTRY_COMPARE(evaluate(QStringLiteral("splitView.get(1).SplitView.columnSpan")).toInt(), 6);

        page->setProperty("orientation", int(Qt::PortraitOrientation));
        QTRY_COMPARE(split->property("maxActiveItems").toInt(), 1);
        if (canCheckGeometry)
            QTRY_VERIFY(qAbs(second->width() - split->width()) < 2);
    }

    void syncReviewIsConnectedToClient()
    {
        ProgressClient client;
        client.sharedChanges = {
            QVariantMap{{"path", "new.txt"}, {"action", "create-placeholder"}}
        };
        const QDir source = QFileInfo(QStringLiteral(WHEEL_FIXTURE_PATH)).dir();
        QQuickView view;
        view.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &client);
        view.setResizeMode(QQuickView::SizeRootObjectToView);
        view.resize(1200, 800);
        QQmlComponent *component = new QQmlComponent(view.engine(), &view);
        const QString url = QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/pages/FilesPage.qml"))).toString();
        component->setData(QStringLiteral(
            "import QtQuick 2.0\n"
            "import Sailfish.Silica 1.0\n"
            "ApplicationWindow { initialPage: \"%1\" }\n").arg(url).toUtf8(),
            QUrl::fromLocalFile(source.absoluteFilePath(
                QStringLiteral("../../qml/pages/SyncIntegrationTest.qml"))));
        QObject *window = component->create(view.rootContext());
        QVERIFY2(window, qPrintable(component->errorString()));
        view.setContent(QUrl(), component, window);
        QQuickItem *root = qobject_cast<QQuickItem *>(window);
        QVERIFY(root);
        QQuickItem *filesPage = nullptr;
        QTRY_VERIFY((filesPage = findVisualItem(root, QStringLiteral("filesAppBar"))));
        QQuickItem *filesRoot = findVisualItem(root, QStringLiteral("filesPage"));
        QVERIFY(filesRoot);
        filesRoot->setProperty("orientation", int(Qt::LandscapeOrientation));
        QQuickItem *sync = findVisualItem(filesPage, QStringLiteral("syncNowAction"));
        QVERIFY(sync);
        QVERIFY(QMetaObject::invokeMethod(sync, "clicked", Qt::DirectConnection,
                                           Q_ARG(QQuickMouseEvent *, nullptr)));
        QCOMPARE(client.syncRequests, 1);
        emit client.sharedReviewReady();
        QQuickItem *review = nullptr;
        QTRY_VERIFY((review = findVisualItem(root, QStringLiteral("syncReviewPage"))));
        QQuickItem *pane = findVisualItem(root, QStringLiteral("syncReviewPane"));
        QQuickItem *browser = findVisualItem(root, QStringLiteral("fileBrowserPanel"));
        QQuickItem *split = findVisualItem(root, QStringLiteral("fileBrowserSplitView"));
        QVERIFY(pane);
        QVERIFY(browser);
        QVERIFY(split);
        filesPage = findVisualItem(root, QStringLiteral("filesAppBar"));
        QVERIFY(filesPage);
        if (QGuiApplication::platformName() != QStringLiteral("minimal")) {
            QTRY_VERIFY(browser->width() > pane->width());
            QTRY_VERIFY(qAbs(pane->width() / split->width() - 1.0 / 3.0) < 0.1);
        }
        QCOMPARE(review->property("changes").toList(), client.sharedChanges);
        QQuickItem *confirm = findVisualItem(review, QStringLiteral("confirmSyncChanges"));
        QVERIFY(confirm);
        QVERIFY(review->property("attachedToClient").toBool());
        QTRY_VERIFY(confirm->property("enabled").toBool());
        client.sharedBusy = true;
        emit client.changed();
        QTRY_VERIFY(!review->property("actionAvailable").toBool());
        QTRY_VERIFY(!confirm->property("enabled").toBool());
        client.sharedBusy = false;
        emit client.changed();
        QTRY_VERIFY(confirm->property("enabled").toBool());
        QCOMPARE(split->y(), qreal(0));
        QCOMPARE(split->height(), filesRoot->height());
        QQuickItem *confirmLabel = findVisualItem(confirm, QStringLiteral("confirmSyncChangesLabel"));
        QVERIFY(confirmLabel);
        QCOMPARE(confirmLabel->property("text").toString(), QStringLiteral("Apply"));
        QVERIFY(QMetaObject::invokeMethod(confirm, "clicked", Qt::DirectConnection,
                                           Q_ARG(QQuickMouseEvent *, nullptr)));
        QCOMPARE(client.confirmRequests, 1);
        client.sharedChanges = {
            QVariantMap{{"path", "changed.txt"}, {"action", "update-placeholder"}}
        };
        emit client.changed();
        emit client.sharedReviewReady();
        QTRY_COMPARE(review->property("changes").toList(), client.sharedChanges);
        emit client.sharedSyncApplied();
        QTRY_COMPARE(split->property("count").toInt(), 1);
        QCOMPARE(filesRoot->property("activePath").toString(), QString());
    }

    void syncReviewUsesNativeSplitViewAndEmitsDecisions()
    {
        const QDir source = QFileInfo(QStringLiteral(WHEEL_FIXTURE_PATH)).dir();
        const int orientations[] = {
            int(Qt::PortraitOrientation),
            int(Qt::LandscapeOrientation)
        };
        for (int orientation : orientations) {
            QQuickView view;
            view.setResizeMode(QQuickView::SizeRootObjectToView);
            view.resize(orientation == int(Qt::PortraitOrientation) ? 480 : 1200, 800);
            QQmlComponent *appComponent = new QQmlComponent(view.engine(), &view);
            const QString pageUrl = QUrl::fromLocalFile(source.absoluteFilePath(
                QStringLiteral("../../qml/pages/SyncReviewPage.qml"))).toString();
            const QByteArray appSource = QStringLiteral(
                "import QtQuick 2.0\n"
                "import Sailfish.Silica 1.0\n"
                "ApplicationWindow { initialPage: \"%1\" }\n").arg(pageUrl).toUtf8();
            appComponent->setData(appSource, QUrl::fromLocalFile(
                source.absoluteFilePath(QStringLiteral("../../qml/pages/SyncReviewTest.qml"))));
            QObject *appWindow = appComponent->create(view.rootContext());
            QVERIFY2(appWindow, qPrintable(appComponent->errorString()));
            view.setContent(QUrl(), appComponent, appWindow);
            QQuickItem *appRoot = qobject_cast<QQuickItem *>(appWindow);
            QVERIFY(appRoot);

            QQuickItem *page = nullptr;
            QTRY_VERIFY((page = findVisualItem(appRoot,
                                               QStringLiteral("syncReviewPage"))));
            QVERIFY(page);
            page->setProperty("orientation", orientation);
            const QString longPath = QStringLiteral("folder/") + QString(200, QLatin1Char('a'))
                + QStringLiteral(".txt");
            page->setProperty("changes", QVariantList{
                QVariantMap{{"path", longPath}, {"action", "upload"}},
                QVariantMap{{"path", "folder/conflict.txt"}, {"action", "conflict"},
                            {"copyLocations", QStringList{"/home/user/.AuroOo-open-test/conflict.txt"}},
                            {"replaceLocalFolder", true}, {"restoreMissingOpenedFile", true}}
            });

            QQuickItem *firstPath = nullptr;
            QQuickItem *firstAction = nullptr;
            QQuickItem *secondAction = nullptr;
            QTRY_VERIFY((firstPath = findVisualItem(page,
                QStringLiteral("syncChangePath:0"))));
            QTRY_VERIFY((firstAction = findVisualItem(page,
                QStringLiteral("syncChangeAction:0"))));
            QTRY_VERIFY((secondAction = findVisualItem(page,
                QStringLiteral("syncChangeAction:1"))));
            QCOMPARE(firstPath->property("text").toString(), longPath);
            QCOMPARE(firstPath->property("elide").toInt(), int(Qt::ElideRight));
            if (firstPath->width() > 0)
                QTRY_VERIFY(firstPath->property("truncated").toBool());
            QCOMPARE(firstAction->property("text").toString(), QStringLiteral("Upload"));
            QCOMPARE(firstAction->property("color").value<QColor>(), QColor(QStringLiteral("#0a84ff")));
            QCOMPARE(secondAction->property("text").toString(), QStringLiteral("Replace on device"));
            QCOMPARE(secondAction->property("color").value<QColor>(), QColor(QStringLiteral("#ffcc00")));
            if (firstPath->width() > 0)
                QVERIFY(firstPath->x() + firstPath->width() <= firstAction->x());
            QQuickItem *copyLocations = nullptr;
            QTRY_VERIFY((copyLocations = findVisualItem(page,
                QStringLiteral("syncCopyPath:1:0"))));
            QCOMPARE(copyLocations->property("text").toString(),
                     QStringLiteral("/home/user/.AuroOo-open-test/conflict.txt"));
            QCOMPARE(copyLocations->property("elide").toInt(), int(Qt::ElideRight));
            QVERIFY(copyLocations->property("visible").toBool());
            QVERIFY(!findVisualItem(page, QStringLiteral("syncChangeDescription:0")));
            QSignalSpy accepted(page, SIGNAL(accepted()));
            QSignalSpy rejected(page, SIGNAL(rejected()));
            QQuickItem *confirm = findVisualItem(page,
                QStringLiteral("confirmSyncChanges"));
            QQuickItem *cancel = findVisualItem(page,
                QStringLiteral("cancelSyncReview"));
            QVERIFY(confirm);
            QVERIFY(cancel);
            QTRY_VERIFY(confirm->property("enabled").toBool());
            QVERIFY(page->property("canAccept").toBool());
            QVERIFY(QMetaObject::invokeMethod(confirm, "clicked", Qt::DirectConnection,
                                               Q_ARG(QQuickMouseEvent *, nullptr)));
            QCOMPARE(accepted.count(), 1);
            page->setProperty("changes", QVariantList{
                QVariantMap{{"path", "folder"}, {"action", "delete-remote-directory"}},
                QVariantMap{{"path", "new-folder"}, {"action", "create-remote-directory"}}
            });
            QTRY_VERIFY(confirm->property("enabled").toBool());
            QQuickItem *deleteAction = nullptr;
            QQuickItem *createAction = nullptr;
            QTRY_VERIFY((deleteAction = findVisualItem(page, QStringLiteral("syncChangeAction:0"))));
            QTRY_VERIFY((createAction = findVisualItem(page, QStringLiteral("syncChangeAction:1"))));
            QTRY_COMPARE(deleteAction->property("text").toString(), QStringLiteral("Delete from server"));
            QCOMPARE(createAction->property("text").toString(), QStringLiteral("Create on server"));
            QCOMPARE(createAction->property("color").value<QColor>(), QColor(QStringLiteral("#35c759")));
            QVERIFY(deleteAction->property("color").value<QColor>()
                    != createAction->property("color").value<QColor>());
            page->setProperty("changes", QVariantList{
                QVariantMap{{"path", "folder/file.txt"}, {"action", "upload"}}
            });
            QTRY_VERIFY(confirm->property("enabled").toBool());
            QVERIFY(QMetaObject::invokeMethod(confirm, "clicked", Qt::DirectConnection,
                                               Q_ARG(QQuickMouseEvent *, nullptr)));
            QCOMPARE(accepted.count(), 2);
            QVERIFY(QMetaObject::invokeMethod(cancel, "clicked", Qt::DirectConnection,
                                               Q_ARG(QQuickMouseEvent *, nullptr)));
            QCOMPARE(rejected.count(), 1);
        }
    }

#else
    void mouseNavigation_data()
    {
        QTest::addColumn<int>("orientation");
        QTest::newRow("portrait") << int(Qt::PortraitOrientation);
        QTest::newRow("landscape") << int(Qt::LandscapeOrientation);
    }

    void mouseNavigation()
    {
        QFETCH(int, orientation);
        ProgressClient client;
        QQuickView view;
        view.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &client);
        view.setResizeMode(QQuickView::SizeRootObjectToView);
        view.resize(1200, 800);
        const QDir source = QFileInfo(QStringLiteral(WHEEL_FIXTURE_PATH)).dir();
        view.setSource(QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/pages/FilesPage.qml"))));
        QVERIFY2(view.status() == QQuickView::Ready, qPrintable(view.errors().isEmpty()
                 ? QString() : view.errors().first().toString()));
        QQuickItem *page = view.rootObject();
        QVERIFY(page);
        page->setVisible(true);
        page->setProperty("orientation", orientation);
        QQuickItem *split = findVisualItem(page, QStringLiteral("fileBrowserSplitView"));
        QVERIFY(split);
        QQuickItem *rootPanel = nullptr;
        QTRY_VERIFY((rootPanel = findVisualItem(page, QStringLiteral("fileBrowserPanel"))));
        QVERIFY(QMetaObject::invokeMethod(rootPanel, "folderActivated",
                    Q_ARG(QString, QStringLiteral("folder")), Q_ARG(QString, QString())));
        QTRY_COMPARE(page->property("activePath").toString(), QStringLiteral("folder"));
        QQuickItem *child = qobject_cast<QQuickItem *>(
            QQmlExpression(QQmlEngine::contextForObject(page), page,
                           QStringLiteral("splitView.get(1)")).evaluate().value<QObject *>());
        QVERIFY(child);
        QVERIFY(QMetaObject::invokeMethod(child, "folderActivated",
                    Q_ARG(QString, QStringLiteral("folder/sub")),
                    Q_ARG(QString, QStringLiteral("folder"))));
        QTRY_COMPARE(page->property("activePath").toString(), QStringLiteral("folder/sub"));
        QQuickItem *hitArea = findVisualItem(page, QStringLiteral("historyButtons"));
        QVERIFY(hitArea);
        QVERIFY(hitArea->isVisible());
        QCOMPARE(hitArea->acceptedMouseButtons(), Qt::MouseButtons(Qt::BackButton | Qt::ForwardButton));
        QTest::mouseClick(&view, Qt::BackButton, Qt::NoModifier, QPoint(100, 400));
        QTRY_COMPARE(page->property("activePath").toString(), QStringLiteral("folder"));
        QCOMPARE(split->property("count").toInt(), 2);
        QTest::mouseClick(&view, Qt::BackButton, Qt::NoModifier, QPoint(100, 400));
        QTRY_COMPARE(page->property("activePath").toString(), QString());
        QCOMPARE(split->property("count").toInt(), 1);
        QTest::mouseClick(&view, Qt::BackButton, Qt::NoModifier, QPoint(100, 400));
        QCOMPARE(page->property("activePath").toString(), QString());
        QTest::mouseClick(&view, Qt::ForwardButton, Qt::NoModifier, QPoint(100, 400));
        QTRY_COMPARE(page->property("activePath").toString(), QStringLiteral("folder"));
        QTest::mouseClick(&view, Qt::ForwardButton, Qt::NoModifier, QPoint(100, 400));
        QTRY_COMPARE(page->property("activePath").toString(), QStringLiteral("folder/sub"));
        QCOMPARE(split->property("count").toInt(), 3);
        QTest::mouseClick(&view, Qt::BackButton, Qt::NoModifier, QPoint(100, 400));
        QTRY_COMPARE(page->property("activePath").toString(), QStringLiteral("folder"));
        child = qobject_cast<QQuickItem *>(
            QQmlExpression(QQmlEngine::contextForObject(page), page,
                           QStringLiteral("splitView.get(1)")).evaluate().value<QObject *>());
        QVERIFY(child);
        QVERIFY(QMetaObject::invokeMethod(child, "folderActivated",
                    Q_ARG(QString, QStringLiteral("folder/other")),
                    Q_ARG(QString, QStringLiteral("folder"))));
        QTRY_COMPARE(page->property("activePath").toString(), QStringLiteral("folder/other"));
        QTest::mouseClick(&view, Qt::ForwardButton, Qt::NoModifier, QPoint(100, 400));
        QCOMPARE(page->property("activePath").toString(), QStringLiteral("folder/other"));
        QQmlExpression pop(QQmlEngine::contextForObject(page), page,
                           QStringLiteral("splitView.pop(splitView.get(1), SplitView.Immediate)"));
        pop.evaluate();
        QVERIFY2(!pop.hasError(), qPrintable(pop.error().toString()));
        QTRY_COMPARE(page->property("activePath").toString(), QStringLiteral("folder"));
        QTest::mouseClick(&view, Qt::BackButton, Qt::NoModifier, QPoint(100, 400));
        QTRY_COMPARE(page->property("activePath").toString(), QStringLiteral("folder/other"));
        QTest::qWait(400);
    }

    void restoredSessionStartsOnFileBrowser()
    {
        ProgressClient client;
        client.online = false;
        client.notice = QStringLiteral("Restoring sign-in");
        QQuickView view;
        view.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &client);
        view.setResizeMode(QQuickView::SizeRootObjectToView);
        view.resize(600, 800);
        const QDir source = QFileInfo(QStringLiteral(WHEEL_FIXTURE_PATH)).dir();
        view.setSource(QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/NextcloudFiles.qml"))));
        QVERIFY2(view.status() == QQuickView::Ready, qPrintable(view.errors().isEmpty()
                 ? QString() : view.errors().first().toString()));
        QQuickItem *split = nullptr;
        QTRY_VERIFY((split = findVisualItem(view.rootObject(),
                                            QStringLiteral("fileBrowserSplitView"))));
        QCOMPARE(split->property("count").toInt(), 1);
        QQuickItem *reconnect = findVisualItem(view.rootObject(),
            QStringLiteral("reconnectAction"));
        QVERIFY(reconnect);
        QCOMPARE(reconnect->property("context").toString(),
                 QStringLiteral("Retry connection"));
    }

#endif
#ifndef NAVIGATION_TESTS_ONLY
    void openFolderHighlightedOnlyWhileNextPanelExists()
    {
        ProgressClient client;
        client.customFiles = {
            QVariantMap{{"path", "folder"}, {"name", "folder"}, {"isDirectory", true}},
            QVariantMap{{"path", "other"}, {"name", "other"}, {"isDirectory", true}}
        };
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &client);
        const QDir source = QFileInfo(QStringLiteral(WHEEL_FIXTURE_PATH)).dir();
        QQmlComponent component(&engine, QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/pages/FilesPage.qml"))));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> page(component.create());
        QVERIFY2(page, qPrintable(component.errorString()));
        QQuickItem *root = qobject_cast<QQuickItem *>(page.data());
        root->setWidth(1200);
        root->setHeight(800);
        page->setProperty("orientation", int(Qt::LandscapeOrientation));
        QQuickItem *split = findVisualItem(root, QStringLiteral("fileBrowserSplitView"));
        QVERIFY(split);
        QQuickItem *panel = nullptr;
        QTRY_VERIFY((panel = findVisualItem(root, QStringLiteral("fileBrowserPanel"))));
        QQuickItem *highlight = nullptr;
        QTRY_VERIFY((highlight = findVisualItem(panel, QStringLiteral("openFolderHighlight:folder"))));
        QVERIFY(!highlight->isVisible());
        QVERIFY(QMetaObject::invokeMethod(panel, "folderActivated",
                    Q_ARG(QString, QStringLiteral("folder")),
                    Q_ARG(QString, QString())));
        QTRY_COMPARE(split->property("count").toInt(), 2);
        QTRY_COMPARE(panel->property("openChildPath").toString(), QStringLiteral("folder"));
        QQuickItem *folderRow = findVisualItem(panel, QStringLiteral("fileItem:folder"));
        QVERIFY(folderRow);
        QVERIFY(folderRow->property("openInNextPanel").toBool());
        QQuickItem *otherRow = nullptr;
        QTRY_VERIFY((otherRow = findVisualItem(panel, QStringLiteral("fileItem:other"))));
        QVERIFY(!otherRow->property("openInNextPanel").toBool());
        QVERIFY(QMetaObject::invokeMethod(panel, "folderActivated",
                    Q_ARG(QString, QStringLiteral("other")),
                    Q_ARG(QString, QString())));
        QTRY_COMPARE(panel->property("openChildPath").toString(), QStringLiteral("other"));
        QVERIFY(!folderRow->property("openInNextPanel").toBool());
        QVERIFY(otherRow->property("openInNextPanel").toBool());
        QQmlExpression pop(QQmlEngine::contextForObject(page.data()), page.data(),
                           QStringLiteral("splitView.pop(splitView.get(0), SplitView.Immediate)"));
        pop.evaluate();
        QVERIFY2(!pop.hasError(), qPrintable(pop.error().toString()));
        QTRY_COMPARE(split->property("count").toInt(), 1);
        QTRY_VERIFY(panel->property("openChildPath").toString().isEmpty());
        QVERIFY(!otherRow->property("openInNextPanel").toBool());
    }

    void uploadingRowShowsItsProgress()
    {
        ProgressClient client;
        client.uploading = true;
        client.uploads.insert(QStringLiteral("file.txt"), 0.4);
        QQuickView panel;
        panel.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &client);
        panel.setResizeMode(QQuickView::SizeRootObjectToView);
        panel.resize(600, 800);
        const QDir source = QFileInfo(QStringLiteral(WHEEL_FIXTURE_PATH)).dir();
        panel.setSource(QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/pages/FileBrowserPanel.qml"))));
        QVERIFY2(panel.status() == QQuickView::Ready, qPrintable(panel.errors().isEmpty()
                 ? QString() : panel.errors().first().toString()));
        QQuickItem *bar = nullptr;
        QTRY_VERIFY((bar = findVisualItem(panel.rootObject(),
                                         QStringLiteral("downloadProgress:file.txt"))));
        QVERIFY(bar->isVisible());
        QCOMPARE(bar->property("value").toDouble(), 0.4);
    }

    void refreshPreservesScrollAndSelectedFile()
    {
        ProgressClient client;
        for (int i = 0; i < 30; ++i)
            client.customFiles.append(QVariantMap{{"path", QString::number(i)},
                                                   {"name", QString::number(i)},
                                                   {"isDirectory", false}, {"size", 1}});
        QQuickView panel;
        panel.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &client);
        panel.setResizeMode(QQuickView::SizeRootObjectToView);
        panel.resize(600, 300);
        const QDir source = QFileInfo(QStringLiteral(WHEEL_FIXTURE_PATH)).dir();
        panel.setSource(QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/pages/FileBrowserPanel.qml"))));
        QVERIFY(panel.status() == QQuickView::Ready);
        QQuickItem *list = findVisualItem(panel.rootObject(), QStringLiteral("fileList"));
        QVERIFY(list);
        list->setProperty("currentIndex", 10);
        list->setProperty("contentY", 500);
        const qreal position = list->property("contentY").toReal();
        client.customFiles.prepend(QVariantMap{{"path", "new"}, {"name", "new"},
                                               {"isDirectory", false}, {"size", 1}});
        emit client.directoryChanged(QString());
        QCOMPARE(list->property("currentIndex").toInt(), 11);
        QCOMPARE(list->property("contentY").toReal(), position);
    }

    void pullToRefreshTargetsPanelAndCompletes()
    {
        for (const QSize size : {QSize(400, 800), QSize(800, 400)}) {
            for (const bool empty : {false, true}) {
                ProgressClient client;
                client.emptyFolder = empty;
                QQuickView view;
                view.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &client);
                view.setResizeMode(QQuickView::SizeRootObjectToView);
                view.resize(size);
                const QDir source = QFileInfo(QStringLiteral(WHEEL_FIXTURE_PATH)).dir();
                view.setSource(QUrl::fromLocalFile(source.absoluteFilePath(
                    QStringLiteral("../../qml/pages/FileBrowserPanel.qml"))));
                QVERIFY2(view.status() == QQuickView::Ready, qPrintable(view.errors().isEmpty()
                         ? QString() : view.errors().first().toString()));
                QObject *panel = view.rootObject();
                panel->setProperty("path", QStringLiteral("folder"));
                QSignalSpy activation(panel, SIGNAL(panelActivated(QString)));
                QQmlExpression trigger(QQmlEngine::contextForObject(panel), panel,
                                       QStringLiteral("fileList.PullToRefresh.fireRefresh()"));
                trigger.evaluate();
                QVERIFY2(!trigger.hasError(), qPrintable(trigger.error().toString()));
                QCOMPARE(client.refreshedPaths, QStringList{QStringLiteral("folder")});
                QCOMPARE(activation.count(), 1);
                QCOMPARE(activation.first().first().toString(), QStringLiteral("folder"));
                QVERIFY(panel->property("refreshing").toBool());
                trigger.evaluate();
                QCOMPARE(client.refreshedPaths.size(), 1);
                QObject otherPanel;
                emit client.directoryRefreshFinished(&otherPanel, client.refreshSequence, true);
                QVERIFY(panel->property("refreshing").toBool());
                emit client.directoryRefreshFinished(panel, client.refreshSequence + 1, true);
                QVERIFY(panel->property("refreshing").toBool());
                emit client.directoryRefreshFinished(panel, client.refreshSequence, !empty);
                QVERIFY(!panel->property("refreshing").toBool());
            }
        }
    }

    void pullToRefreshHandlesOfflineAndNavigation()
    {
        ProgressClient client;
        QQuickView view;
        view.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &client);
        view.setResizeMode(QQuickView::SizeRootObjectToView);
        view.resize(400, 800);
        const QDir source = QFileInfo(QStringLiteral(WHEEL_FIXTURE_PATH)).dir();
        view.setSource(QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/pages/FileBrowserPanel.qml"))));
        QVERIFY(view.status() == QQuickView::Ready);
        QObject *panel = view.rootObject();
        QQmlExpression trigger(QQmlEngine::contextForObject(panel), panel,
                               QStringLiteral("fileList.PullToRefresh.fireRefresh()"));
        trigger.evaluate();
        QVERIFY2(!trigger.hasError(), qPrintable(trigger.error().toString()));
        QVERIFY(panel->property("refreshing").toBool());
        const int oldSequence = client.refreshSequence;
        panel->setProperty("path", QStringLiteral("other"));
        QVERIFY(!panel->property("refreshing").toBool());
        emit client.directoryRefreshFinished(panel, oldSequence, true);
        QVERIFY(!panel->property("refreshing").toBool());
        client.online = false;
        emit client.onlineReadyChanged();
        emit client.changed();
        trigger.evaluate();
        QCOMPARE(client.refreshedPaths.last(), QStringLiteral("other"));
        QVERIFY(!panel->property("refreshing").toBool());
    }

    void renameEditsInline()
    {
        ProgressClient client;
        QQuickView panel;
        panel.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &client);
        panel.setResizeMode(QQuickView::SizeRootObjectToView);
        panel.resize(600, 800);
        const QDir source = QFileInfo(QStringLiteral(WHEEL_FIXTURE_PATH)).dir();
        panel.setSource(QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/pages/FileBrowserPanel.qml"))));
        QVERIFY(panel.status() == QQuickView::Ready);
        QQuickItem *row = nullptr;
        QTRY_VERIFY((row = findVisualItem(panel.rootObject(), QStringLiteral("fileItem:file.txt"))));
        QVERIFY(QMetaObject::invokeMethod(row, "beginRename"));
        QQuickItem *field = findVisualItem(row, QStringLiteral("inlineRename:file.txt"));
        QVERIFY(field);
        QVERIFY(field->isVisible());
        field->setProperty("text", QStringLiteral("../bad"));
        QQuickItem *button = findVisualItem(row, QStringLiteral("applyRename:file.txt"));
        QVERIFY(button);
        QVERIFY(!button->property("enabled").toBool());
        QVERIFY(QMetaObject::invokeMethod(row, "commitRename"));
        QVERIFY(client.renamedName.isEmpty());
        field->setProperty("text", QStringLiteral("new.txt"));
        QVERIFY(button->isVisible());
        QVERIFY(button->property("enabled").toBool());
        QCOMPARE(field->parentItem(), button->parentItem());
        QVERIFY(field->x() + field->width() <= button->x());
        QCOMPARE(button->x() + button->width(), button->parentItem()->width());
        void *mouseEvent = nullptr;
        QVERIFY(QMetaObject::invokeMethod(button, "clicked",
                                          QGenericArgument("QQuickMouseEvent*", &mouseEvent)));
        QCOMPARE(client.renamedPath, QStringLiteral("file.txt"));
        QCOMPARE(client.renamedName, QStringLiteral("new.txt"));
        QVERIFY(!field->isVisible());
    }

    void deleteUsesCancelableCountdown()
    {
        ProgressClient client;
        QQuickView panel;
        panel.rootContext()->setContextProperty(QStringLiteral("nextcloudClient"), &client);
        panel.setResizeMode(QQuickView::SizeRootObjectToView);
        panel.resize(600, 800);
        const QDir source = QFileInfo(QStringLiteral(WHEEL_FIXTURE_PATH)).dir();
        panel.setSource(QUrl::fromLocalFile(source.absoluteFilePath(
            QStringLiteral("../../qml/pages/FileBrowserPanel.qml"))));
        QVERIFY(panel.status() == QQuickView::Ready);
        QQuickItem *row = nullptr;
        QTRY_VERIFY((row = findVisualItem(panel.rootObject(), QStringLiteral("fileItem:file.txt"))));
        QVERIFY(QMetaObject::invokeMethod(row, "beginDelete"));
        QObject *remorse = row->property("pendingRemoval").value<QObject *>();
        QVERIFY(remorse);
        QVERIFY(remorse->property("pending").toBool());
        QVERIFY(client.deletedPath.isEmpty());
        QVERIFY(QMetaObject::invokeMethod(remorse, "cancel"));
        QVERIFY(client.deletedPath.isEmpty());
        QVERIFY(QMetaObject::invokeMethod(row, "beginDelete"));
        remorse = row->property("pendingRemoval").value<QObject *>();
        QVERIFY(remorse);
        QVERIFY(QMetaObject::invokeMethod(remorse, "trigger"));
        QCOMPARE(client.deletedPath, QStringLiteral("file.txt"));
    }
#endif
};

QTEST_MAIN(QmlWheelTests)
#include "qmlwheel_tests.moc"

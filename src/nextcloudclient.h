#ifndef NEXTCLOUDCLIENT_H
#define NEXTCLOUDCLIENT_H

#include <QByteArray>
#include <QDateTime>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QNetworkAccessManager>
#include <QObject>
#include <QQueue>
#include <QPointer>
#include <QScopedPointer>
#include <QSet>
#include <QString>
#include <QThreadPool>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>
#include <QUrl>
#include <QXmlStreamReader>

#include <RuntimeManager/Task>

#include <functional>
#include <memory>

#include "sharedstate.h"

class QNetworkReply;
class QQuickImageProvider;
class QSaveFile;
struct SharedLocalMonitor;
class ProfileAvatarImageProvider;
struct ProfileAvatarData;

class NextcloudClient : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(bool authenticated READ authenticated NOTIFY authenticatedChanged)
    Q_PROPERTY(QString profileDisplayName READ profileDisplayName NOTIFY profileChanged)
    Q_PROPERTY(QUrl profileAvatarUrl READ profileAvatarUrl NOTIFY profileChanged)
    Q_PROPERTY(bool onlineReady READ onlineReady NOTIFY onlineReadyChanged)
    Q_PROPERTY(QString sessionNotice READ sessionNotice NOTIFY sessionNoticeChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    Q_PROPERTY(QVariantList files READ files NOTIFY filesChanged)
    Q_PROPERTY(bool syncing READ syncing NOTIFY syncingChanged)
    Q_PROPERTY(QString syncStatus READ syncStatus NOTIFY syncStatusChanged)
    Q_PROPERTY(QString sharedSyncError READ sharedSyncError NOTIFY syncStatusChanged)
    Q_PROPERTY(bool sharedReviewRequired READ sharedReviewRequired NOTIFY syncStatusChanged)
    Q_PROPERTY(QString lastSync READ lastSync NOTIFY lastSyncChanged)
    Q_PROPERTY(QVariantList recentFiles READ recentFiles NOTIFY recentFilesChanged)
    Q_PROPERTY(bool serverConnected READ serverConnected
               NOTIFY connectionStatusChanged)
    Q_PROPERTY(QString lastConnection READ lastConnection
               NOTIFY connectionStatusChanged)
    Q_PROPERTY(bool persistentFeaturesAvailable READ persistentFeaturesAvailable
               NOTIFY persistentFeaturesAvailableChanged)
    Q_PROPERTY(bool hasOfflinePins READ hasOfflinePins NOTIFY pinsChanged)
    Q_PROPERTY(QString secureStorageWarning READ secureStorageWarning
               NOTIFY secureStorageWarningChanged)
    Q_PROPERTY(QVariantMap downloadProgress READ downloadProgress
               NOTIFY downloadProgressChanged)
    Q_PROPERTY(QVariantMap backgroundDownloadProgress READ backgroundDownloadProgress
               NOTIFY backgroundProgressChanged)
    Q_PROPERTY(bool backgroundSyncing READ backgroundSyncing
               NOTIFY backgroundProgressChanged)
    Q_PROPERTY(bool offlineListSynced READ offlineListSynced
               NOTIFY offlineListSyncedChanged)
    Q_PROPERTY(bool offlineSyncFailed READ offlineSyncFailed
               NOTIFY offlineListSyncedChanged)
    Q_PROPERTY(bool fileOperationInProgress READ fileOperationInProgress
               NOTIFY fileOperationInProgressChanged)
    Q_PROPERTY(QVariantMap uploadProgress READ uploadProgress NOTIFY uploadProgressChanged)
    Q_PROPERTY(QVariantMap storageQuota READ storageQuota NOTIFY storageQuotaChanged)
    Q_PROPERTY(QString lastActiveDirectory READ lastActiveDirectory NOTIFY lastActiveDirectoryChanged)
    Q_PROPERTY(bool sharedScanBusy READ sharedScanBusy NOTIFY sharedScanChanged)
    Q_PROPERTY(QVariantList sharedSyncChanges READ sharedSyncChanges NOTIFY sharedScanChanged)
    Q_PROPERTY(QString sharedLastSync READ sharedLastSync NOTIFY sharedScanChanged)

public:
    explicit NextcloudClient(QObject *parent = nullptr,
                             QNetworkAccessManager *network = nullptr);
    ~NextcloudClient() override;

    bool busy() const;
    bool authenticated() const;
    QString profileDisplayName() const;
    QUrl profileAvatarUrl() const;
    QQuickImageProvider *takeProfileAvatarImageProvider();
    bool onlineReady() const;
    QString sessionNotice() const;
    QString errorMessage() const;
    QVariantList files() const;
    bool syncing() const;
    QString syncStatus() const;
    QString sharedSyncError() const;
    bool sharedReviewRequired() const;
    QString lastSync() const;
    QVariantList recentFiles() const;
    bool serverConnected() const;
    QString lastConnection() const;
    bool persistentFeaturesAvailable() const;
    bool hasOfflinePins() const;
    QString secureStorageWarning() const;
    QVariantMap downloadProgress() const;
    QVariantMap backgroundDownloadProgress() const;
    bool backgroundSyncing() const;
    bool offlineListSynced() const;
    bool offlineSyncFailed() const;
    bool fileOperationInProgress() const;
    QVariantMap uploadProgress() const;
    QVariantMap storageQuota() const;
    QString lastActiveDirectory() const;
    bool sharedScanBusy() const;
    QVariantList sharedSyncChanges() const;
    QString sharedLastSync() const;

    Q_INVOKABLE QVariantList filesForPath(const QString &path) const;
    Q_INVOKABLE bool isPinned(const QString &path) const;
    Q_INVOKABLE bool isExplicitlyPinned(const QString &path) const;
    Q_INVOKABLE void login(const QString &serverAddress,
                           const QString &username,
                           const QString &password,
                           const QString &vaultPassword);
    Q_INVOKABLE void browserLogin(const QString &serverAddress);
    Q_INVOKABLE void cancelBrowserLogin();
    void resumeLogin();
    void requestOpenUri(const QUrl &uri);
    Q_INVOKABLE void retryConnection();
    Q_INVOKABLE void logout();
    Q_INVOKABLE void loadDirectory(const QString &path);
    Q_INVOKABLE void refreshDirectory(const QString &path, QObject *requester, int sequence);
    Q_INVOKABLE void togglePin(const QString &path, bool isDirectory);
    Q_INVOKABLE void deleteRemoteFile(const QString &path, bool isDirectory);
    Q_INVOKABLE void renameRemoteFile(const QString &path, const QString &newName,
                                      bool isDirectory);
    Q_INVOKABLE void openFile(const QString &path, const QString &name);
    Q_INVOKABLE void downloadToDevice(const QString &path);
    Q_INVOKABLE void uploadFile(const QString &directory, const QUrl &fileUrl);
    Q_INVOKABLE void syncNow();
    Q_INVOKABLE void previewSharedSync();
    Q_INVOKABLE void confirmSharedSync();
    Q_INVOKABLE void cancelSharedReview();
    Q_INVOKABLE void checkConnection();
    Q_INVOKABLE void refreshQuota();
    Q_INVOKABLE void setLastActiveDirectory(const QString &path);
    Q_INVOKABLE void requestCoverUpload();

    void runBackgroundSync();
    void startForegroundSyncBridge();

signals:
    void busyChanged();
    void authenticatedChanged();
    void profileChanged();
    void onlineReadyChanged();
    void sessionNoticeChanged();
    void errorMessageChanged();
    void filesChanged();
    void directoryChanged(const QString &path);
    void directoryRefreshFinished(QObject *requester, int sequence, bool success);
    void pinsChanged();
    void syncingChanged();
    void syncStatusChanged();
    void syncStatusNotificationRequested(const QString &message);
    void noticeNotificationRequested(const QString &message);
    void lastSyncChanged();
    void recentFilesChanged();
    void connectionStatusChanged();
    void persistentFeaturesAvailableChanged();
    void secureStorageWarningChanged();
    void downloadProgressChanged();
    void backgroundProgressChanged();
    void offlineListSyncedChanged();
    void syncFinished(bool success);
    void listingRefreshRequested();
    void fileOperationInProgressChanged();
    void uploadProgressChanged();
    void storageQuotaChanged();
    void lastActiveDirectoryChanged();
    void coverUploadRequested();
    void sharedScanChanged();
    void sharedReviewReady();
    void sharedSyncApplied();

private:
    friend class TokenLoginTests;
    void setBusy(bool value);
    void setAuthenticated(bool value);
    void setRestoreOffline(bool value);
    void setSessionNotice(const QString &value);
    bool requireOnline();
    void setErrorMessage(const QString &value);
    void setSyncing(bool value);
    void setSyncStatus(const QString &value, bool notify = true);
    void setLastSync(const QString &value);
    void setServerConnected(bool value);
    void setPersistentFeaturesAvailable(bool value);
    void setSecureStorageWarning(const QString &value);
    void disablePersistentFeatures(const QString &reason);
    void loadLoginRoot();
    void finishLogin(bool success, const QString &failure = QString());
    void finishOfflineLogin();
    void revokeToken(const QUrl &url, const QByteArray &authorization,
                     quint64 requestId);
    void authenticate(const QString &serverAddress, const QString &username,
                      const QString &password, const QString &vaultPassword,
                      bool tokenLogin, bool resuming);
    void resetProfile(const QString &fallbackName);
    void loadCachedAppBarData();
    void loadProfile();
    void pollBrowserLogin(const QUrl &base, const QUrl &endpoint, const QByteArray &token,
                          qint64 deadline, quint64 requestId);
    bool selectAccount();
    bool purgeLegacyFileCache(QString *failure);
    QString accountSetting(const QString &key) const;
    QString tokenDirectory() const;
    void loadDirectoryInternal(const QString &path,
                               const std::function<void(bool)> &completion);
    void sendRequest(const QUrl &url,
                     const QByteArray &method,
                     const QByteArray &body,
                     const QByteArray &depth,
                     const std::function<void(QNetworkReply *)> &handler,
                     bool allowMissing = false, int timeoutMs = 0);
    bool openSecureStore(const QString &password, QString *failure);
    bool saveCredentials();
    bool loadCredentials(const QString &storePath);
    QString secureStorePath() const;
    QString credentialsPath() const;
    void loadLocalState();
    bool saveDirectoryCache();
    void sendMutationRequest(const QString &path, const QByteArray &method,
                             const QUrl &destination,
                             const std::function<void()> &onSuccess,
                             bool isDirectory);
    bool removeLocalPathData(const QString &path);
    bool renameLocalPathData(const QString &path, const QString &newPath);
    void setFileOperationInProgress(bool value);
    bool copyToDownloads(const QString &source, const QString &name,
                         const QString &directory, QString *result);
    bool saveDirectoryListing(const QString &path, const QVariantList &files);
    bool parseCurrentUserId(const QByteArray &response,
                            QString *userId,
                            QString *failure) const;
    bool parseFiles(const QByteArray &response,
                    const QString &directory,
                    QVariantList *files,
                    QString *failure,
                    bool requireSelf = false,
                    QByteArray *selfEtag = nullptr) const;
    QVariantMap parseResponse(QXmlStreamReader &xml) const;
    QUrl remoteUrl(const QString &path, bool isDirectory) const;
    bool isTrustedUrl(const QUrl &url) const;
    QString fileHash(const QString &path) const;
    void downloadFile(const QString &remotePath,
                      const QString &name,
                      const QString &targetPath,
                      const QByteArray &ifNoneMatch,
                      const std::function<void(bool, const QString &, bool,
                                               const QByteArray &, bool)> &handler,
                      const QByteArray &ifMatch = QByteArray(),
                      qint64 maxBytes = -1,
                      bool independentOpen = false);
    void openDuringSync(const QString &path);
    bool openTrackedIndependentCopy(const QString &path, bool *found);
    bool saveIndependentCopy(const QString &path, const QString &directory,
                             const QByteArray &etag, const QByteArray &hash, QString *error);
    bool finishIndependentCopyMaterialization(const QString &path, QString *error,
                                              const QByteArray &restoredEtag = QByteArray(),
                                              const QByteArray &restoredHash = QByteArray());
    void startIndependentCopySync();
    void syncNextIndependentCopy();
    void refreshIndependentCopy(const QString &recordPath, const QJsonObject &data,
                                const QString &path, const QString &directory,
                                const QString &name, const QByteArray &oldHash,
                                const QString &remotePath, const QByteArray &remoteEtag);
    void scheduleNextIndependentCopy();
    bool prepareIndependentBranches(QString *error);
    bool restoreMissingIndependentCopy(const QString &path, QString *error);
    bool independentPathTypeConflict(const QString &path) const;
    QStringList sharedTypeConflictRoots() const;
    bool sharedTypeConflictRequiresRecovery(const QString &path) const;
    bool resolveSharedTypeConflicts(const QStringList &roots, QString *error);
    void applyNextIndependentBranch();
    void verifyIndependentBranch(const QString &recordPath, const QJsonObject &data);
    QQueue<QString> m_independentBranchQueue;
    bool m_independentBranchesPrepared = false;
    void cancelIndependentOpens();
    void setDownloadProgress(const QString &path, qint64 received, qint64 total);
    void updateBackgroundTaskState(RuntimeManager::Task::State state);
    void readBackgroundProgress();
    void refreshBackgroundActivity();
    void publishBackgroundProgress(bool force);
    bool openLocalFile(const QString &path);
    bool openAvailableSharedFile(const QString &path, bool *found, bool openPlaceholder = true);
    QVariantMap pinMap() const;
    bool pathIsWithin(const QString &path, const QString &parent) const;
    QString parentPath(const QString &path) const;
    void configureBackgroundTask();
    void startBackgroundTask(int maximumSeconds);
    void handleBackgroundScheduleResult(const RuntimeManager::Error &error,
                                        quint64 requestId, int maximumSeconds);
    int backgroundDeadlineSeconds() const;
    void reportBackgroundSchedulingError(const RuntimeManager::Error &error);
    void backgroundSyncTimedOut();
    void queuePinReconciliation();
    void scanNextSharedDirectory();
    void scheduleSharedScan(bool processEntries);
    void processSharedScanEntries();
    bool saveSharedScanProgress(QString *failure);
    bool saveSharedScanCheckpoint(QString *failure);
    void restoreSharedRemoteSubtree(const QString &directory);
    void finishSharedScan(const QString &error = QString());
    void finishPinReconciliation();
    QByteArray sharedSnapshotFingerprint() const;
    void validateNextSharedDeletion();
    void verifySharedDeletion(const SyncPlanner::Change &change,
                              const std::function<void()> &onMissing);
    void applyReviewedSharedSync();
    void beginSharedScan();
    void applyNextSharedRemoteDirectory();
    void applyNextSharedUpload();
    void applyNextSharedDelete();
    void applyNextSharedRemoteDirectoryDelete();
    void noteDeletedRemoteChild(const QString &path);
    void applyNextSharedDownload();
    void applyNextSharedLocalDelete();
    void applyNextSharedLocalDirectoryDelete();
    void applySharedLocalDelete(const SyncPlanner::Change &change);
    void applySharedLocalDirectoryDelete(const SyncPlanner::Change &change);
    bool recoverSharedRemoval(QString *failure);
    bool prepareSharedRecovery(QString *recovery, QString *failure);
    void startPendingPlaceholder();
    void finishSharedApply(bool success, const QString &failure = QString());
    void finishBackgroundSharedScan(bool success, const QString &failure = QString());
    void readBackgroundSharedStatus();
    void startLocalBackgroundSync();
    void requestForegroundBackgroundSync();
    void acceptBackgroundSyncRequest(QLocalSocket *socket, qint64 deadline);
    QString syncBridgeDirectory() const;

    QNetworkAccessManager *m_network;
    std::shared_ptr<ProfileAvatarData> m_profileAvatarImage;
    QScopedPointer<ProfileAvatarImageProvider> m_profileAvatarImageProvider;
    QPointer<QNetworkReply> m_profileInfoReply;
    QPointer<QNetworkReply> m_profileAvatarReply;
    QString m_profileDisplayName;
    QUrl m_profileAvatarUrl;
    quint64 m_profileRequestId = 0;
    quint64 m_profileAvatarRevision = 0;
    RuntimeManager::Task m_backgroundTask;
    QTimer m_backgroundSyncDeadline;
    QTimer m_backgroundProgressTimer;
    QTimer m_pinReconcileTimer;
    QTimer m_openMaterializeTimer;
    QTimer m_reconnectTimer;
    QScopedPointer<QLockFile> m_mutationLock;
    QScopedPointer<QLockFile> m_syncBridgeLock;
    QLocalServer m_syncBridgeServer;
    QPointer<QLocalSocket> m_syncBridgePeer;
    QPointer<QLocalSocket> m_syncBridgeClient;
    QString m_syncBridgeDirectoryOverride;
    bool m_delegatedBackgroundSync = false;
    bool m_backgroundMarkerOwned = false;
    bool m_bridgeRequestSent = false;
    bool m_bridgeAccepted = false;
    qint64 m_bridgeAcceptDeadline = 0;
    QByteArray m_bridgeReplyBuffer;
    QElapsedTimer m_backgroundProgressThrottle;
    QList<QNetworkReply *> m_replies;
    QList<QNetworkReply *> m_openReplies;
    quint64 m_openRequestId = 0;
    QThreadPool m_openPreparationPool;
    QUrl m_davUrl;
    QUrl m_collectionUrl;
    QByteArray m_authorizationHeader;
    QByteArray m_secureStorePasswordHash;
    QVariantMap m_directoryCache;
    QJsonObject m_cachedDirectories;
    QVariantMap m_downloadProgress;
    QVariantMap m_openDownloadProgress;
    QVariantMap m_backgroundDownloadProgress;
    QVariantMap m_uploadProgress;
    QVariantMap m_uploadItem;
    QVariantMap m_storageQuota;
    bool m_quotaRequestInFlight = false;
    bool m_quotaRefreshPending = false;
    QSet<QString> m_activeDownloads;
    QSet<QString> m_activeOpenDownloads;
    QString m_secureStoreRoot;
    QString m_pendingUsername;
    QString m_pendingPassword;
    QString m_errorMessage;
    QString m_sessionNotice;
    QString m_syncStatus;
    QString m_lastSync;
    QDateTime m_lastConnection;
    QString m_cacheRoot;
    QString m_accountId;
    quint64 m_requestId;
    bool m_busy;
    bool m_authenticated;
    bool m_restoreOffline;
    bool m_syncing;
    bool m_offlineLoginAllowed;
    bool m_secureStoreAlreadyOpened;
    bool m_secureStorePasswordVerified;
    bool m_persistentFeaturesAvailable;
    bool m_serverConnected;
    bool m_connectionProbeInFlight;
    bool m_tokenLogin;
    bool m_resuming;
    bool m_isBackgroundSync;
    bool m_backgroundSyncing;
    bool m_backgroundRefreshEmitted;
    bool m_fileOperationInProgress;
    bool m_scheduleRequested;
    bool m_scheduleMigrationPending = false;
    RuntimeManager::Task::State m_backgroundTaskState;
    QString m_secureStorageWarning;
    QString m_scheduleWarning;
    QString m_sharedRoot;
    bool m_sharedScanBusy = false;
    bool m_independentCopiesProcessed = false;
    QQueue<QString> m_independentCopyRecords;
    QSet<QString> m_independentCopyConflicts;
    QMap<QString, QStringList> m_independentCopyLocations;
    QMap<QString, QStringList> m_independentCopyMaterializations;
    QMap<QString, QStringList> m_independentCopyMaterializationLocations;
    QSet<QString> m_independentCopyUploadedPaths;
    bool m_openMaterializeRequested = false;
    quint64 m_sharedScanGeneration = 0;
    std::shared_ptr<SharedLocalMonitor> m_localMonitor;
    qint64 m_localFullScanIntervalMs = 15 * 60 * 1000;
    int m_sharedScanDirectoriesSinceCheckpoint = 0;
    bool m_sharedScanDirectoryCompleted = false;
    bool m_sharedScanVerified = false;
    QVariantList m_sharedChanges;
    QVector<SyncPlanner::Change> m_sharedPlan;
    QVector<SyncPlanner::Change> m_sharedDeferredPlan;
    QQueue<QString> m_sharedScanDirectories;
    QQueue<QVariantMap> m_sharedScanEntries;
    int m_sharedScanDirtyCount = 0;
    QSet<QString> m_sharedVisitedDirectories;
    QMap<QString, SyncPlanner::Remote> m_sharedRemoteFiles;
    QMap<QString, SyncPlanner::Remote> m_sharedRemoteDirectories;
    QByteArray m_sharedRemoteRootEtag;
    QMap<QString, SyncPlanner::Local> m_sharedLocalFiles;
    QSet<QString> m_sharedLocalDirectories;
    SharedState::State m_sharedBase;
    QScopedPointer<QLockFile> m_sharedApplyLock;
    QByteArray m_sharedReviewFingerprint;
    quint64 m_sharedPinRevision = 0;
    bool m_sharedApplyPending = false;
    bool m_sharedAutoApply = false;
    QQueue<SyncPlanner::Change> m_sharedRemoteDirectoryQueue;
    QQueue<SyncPlanner::Change> m_sharedUploadQueue;
    bool m_sharedUploadingConflictCopies = false;
    QQueue<SyncPlanner::Change> m_sharedDeleteQueue;
    QQueue<SyncPlanner::Change> m_sharedRemoteDirectoryDeleteQueue;
    QSet<QString> m_sharedDirectoriesChangedByDeletion;
    QQueue<SyncPlanner::Change> m_sharedDownloadQueue;
    QQueue<SyncPlanner::Change> m_sharedLocalDeleteQueue;
    QQueue<SyncPlanner::Change> m_sharedLocalDirectoryDeleteQueue;
    QQueue<SyncPlanner::Change> m_sharedDeletionValidationQueue;
    QUrl m_pendingOpenUri;
    QString m_placeholderSelected;
    QString m_openAfterReviewPath;
    bool m_placeholderOpening = false;
};

#endif

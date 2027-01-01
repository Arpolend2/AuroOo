#include "nextcloudclient.h"
#include "sharedsnapshot.h"
#include "tokenstore.h"
#include "webdavparser.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDataStream>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusError>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusReply>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QImage>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QQuickImageProvider>
#include <QLocale>
#include <QMutex>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSettings>
#include <QSharedPointer>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include <sys/inotify.h>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QUuid>
#include <QXmlStreamReader>
#include <QtConcurrentRun>

#include <auroraapp.h>

#include <algorithm>

struct ProfileAvatarData {
    QMutex mutex;
    QImage image;
    QString id;
};

class ProfileAvatarImageProvider : public QQuickImageProvider
{
public:
    explicit ProfileAvatarImageProvider(const std::shared_ptr<ProfileAvatarData> &image)
        : QQuickImageProvider(QQuickImageProvider::Image), m_image(image)
    {
    }

    QImage requestImage(const QString &id, QSize *size,
                        const QSize &requestedSize) override
    {
        QImage image;
        {
            QMutexLocker lock(&m_image->mutex);
            if (id != m_image->id || m_image->image.isNull())
                return QImage();
            image = m_image->image;
        }
        if (size)
            *size = image.size();
        if (requestedSize.isValid())
            image = image.scaled(requestedSize, Qt::KeepAspectRatio,
                                 Qt::SmoothTransformation);
        return image;
    }

private:
    std::shared_ptr<ProfileAvatarData> m_image;
};

struct SharedLocalMonitor {
    int fd = -1;
    QString root;
    QString account;
    QElapsedTimer lastFullScan;
    qint64 lastFullScanWallMs = 0;
    QMap<int, QString> watches;
    QMap<int, QSet<QString>> fileWatches;
    QMap<QString, SyncPlanner::Local> files;
    QSet<QString> directories;

    ~SharedLocalMonitor()
    {
        if (fd >= 0)
            ::close(fd);
    }
};

namespace {

struct SharedLocalScanResult {
    QMap<QString, SyncPlanner::Local> files;
    QSet<QString> directories;
    QMap<int, QString> watches;
    QMap<int, QSet<QString>> fileWatches;
    QString failure;
    bool success = false;
    bool watching = false;
};

struct IndependentCopyScanResult {
    QQueue<QString> records;
    QSet<QString> conflicts;
    QMap<QString, QStringList> locations;
    QMap<QString, QStringList> materializations;
    QMap<QString, QStringList> materializationLocations;
    QString failure;
};

struct IndependentCopyPreparation {
    QByteArray hash;
    QString failure;
    bool missing = false;
    bool success = false;
};

bool saveIndependentRecord(const QString &path, const QJsonObject &data, QString *error)
{
    const QByteArray bytes = QJsonDocument(data).toJson(QJsonDocument::Compact);
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size()
        || !file.flush() || ::fsync(file.handle()) != 0 || !file.commit()) {
        *error = QCoreApplication::translate("NextcloudClient",
                                            "Could not persist the independent copy journal.");
        return false;
    }
    const int fd = ::open(QFile::encodeName(QFileInfo(path).absolutePath()).constData(),
                          O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    const bool ok = fd >= 0 && ::fsync(fd) == 0;
    if (fd >= 0)
        ::close(fd);
    if (!ok)
        *error = QCoreApplication::translate("NextcloudClient",
                                            "Could not persist the independent copy journal directory.");
    return ok;
}

qint64 monotonicMilliseconds()
{
    QElapsedTimer clock;
    clock.start();
    return clock.msecsSinceReference();
}

bool readLocalChanges(int fd, const QMap<int, QString> &watches,
                      QMap<int, QSet<QString>> *fileWatches, QSet<QString> *paths)
{
    alignas(inotify_event) char buffer[65536];
    for (;;) {
        const ssize_t count = ::read(fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return true;
        if (count <= 0)
            return false;
        ssize_t offset = 0;
        while (offset < count) {
            if (count - offset < ssize_t(sizeof(inotify_event)))
                return false;
            const inotify_event *event = reinterpret_cast<const inotify_event *>(buffer + offset);
            const ssize_t size = sizeof(inotify_event) + event->len;
            if (size > count - offset || (event->mask & (IN_Q_OVERFLOW | IN_UNMOUNT)))
                return false;
            if (fileWatches->contains(event->wd)) {
                if (event->len != 0)
                    return false;
                paths->unite(fileWatches->value(event->wd));
                if (event->mask & IN_IGNORED)
                    fileWatches->remove(event->wd);
                offset += size;
                continue;
            }
            if ((event->mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF))
                || !watches.contains(event->wd) || event->len == 0)
                return false;
            const QByteArray encoded(event->name);
            const QString name = QFile::decodeName(encoded);
            if (encoded.isEmpty() || QFile::encodeName(name) != encoded
                || name.contains(QLatin1Char('/')) || name.contains(QLatin1Char('\\')))
                return false;
            const QString parent = watches.value(event->wd);
            paths->insert(parent.isEmpty() ? name : parent + QLatin1Char('/') + name);
            offset += size;
        }
    }
}

const char kSstoreService[] = "ru.omprussia.sstore";
const char kSstoreObjectPath[] = "/ru/omprussia/sstore";
const char kSstoreInterface[] = "ru.omprussia.sstore";
const int kSstoreOk = 0;
const int kSstoreEmptyContainer = 1;
const int kSstoreIncorrectPassword = 2;
const int kSstoreExpiredPassword = 3;
const int kSstoreRepeatedPassword = 4;
const int kSstoreAlreadyOpened = 5;
const int kSyncIntervalSeconds = 15 * 60;
const int kSyncMaximumSeconds = 15 * 60;
const int kSyncDeadlineSeconds = 14 * 60;
const int kSyncFallbackMaximumSeconds = 60;
const int kSyncFallbackDeadlineSeconds = 55;
const int kBackgroundScheduleVersion = 2;

const QByteArray kPrincipalBody(
    "<?xml version=\"1.0\" encoding=\"utf-8\" ?>"
    "<d:propfind xmlns:d=\"DAV:\">"
    "<d:prop><d:current-user-principal/></d:prop>"
    "</d:propfind>");

const QByteArray kListingBody(
    "<?xml version=\"1.0\" encoding=\"utf-8\" ?>"
    "<d:propfind xmlns:d=\"DAV:\" xmlns:oc=\"http://owncloud.org/ns\" "
    "xmlns:nc=\"http://nextcloud.org/ns\">"
    "<d:prop><d:resourcetype/><d:getcontentlength/><d:getcontenttype/>"
    "<d:getlastmodified/><d:getetag/><oc:share-types/><oc:owner-id/>"
    "<nc:share-attributes/></d:prop>"
    "</d:propfind>");

bool safeFileSuffix(const QString &name, QString *suffix)
{
    const QString candidate = QFileInfo(name).suffix();
    if (candidate.isEmpty() || candidate.size() > 12)
        return false;
    for (int i = 0; i < candidate.size(); ++i) {
        const QChar ch = candidate.at(i);
        if (!ch.isLetterOrNumber())
            return false;
    }
    *suffix = candidate.toLower();
    return true;
}

bool removeLegacyFileCache(const QString &root, QString *failure)
{
    const int rootFd = ::open(QFile::encodeName(root).constData(),
                              O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (rootFd < 0) {
        *failure = NextcloudClient::tr("Could not safely open the old file cache.");
        return false;
    }
    bool ok = true;
    for (const char *name : {"files", "opened"}) {
        const int fd = ::openat(rootFd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            if (errno == ENOENT)
                continue;
            ok = false;
            break;
        }
        DIR *directory = ::fdopendir(fd);
        if (!directory) {
            ::close(fd);
            ok = false;
            break;
        }
        errno = 0;
        while (dirent *entry = ::readdir(directory)) {
            const QByteArray filename(entry->d_name);
            if (filename == "." || filename == "..")
                continue;
            struct stat info;
            if (::fstatat(fd, entry->d_name, &info, AT_SYMLINK_NOFOLLOW) != 0
                || (!S_ISREG(info.st_mode) && !S_ISLNK(info.st_mode))
                || ::unlinkat(fd, entry->d_name, 0) != 0) {
                ok = false;
                break;
            }
            errno = 0;
        }
        if (errno != 0 || ::fsync(fd) != 0)
            ok = false;
        ::closedir(directory);
        if (!ok)
            break;
    }
    if (ok) {
        for (const char *name : {"manifest.json", "opened.json"}) {
            if (::unlinkat(rootFd, name, 0) != 0 && errno != ENOENT) {
                ok = false;
                break;
            }
        }
        if (ok && ::fsync(rootFd) != 0)
            ok = false;
    }
    ::close(rootFd);
    if (!ok)
        *failure = NextcloudClient::tr("Could not remove the old private file cache safely.");
    return ok;
}

QVariantMap jsonObjectToVariantMap(const QJsonObject &object)
{
    return object.toVariantMap();
}

QUrl validatedBaseUrl(const QString &address)
{
    QUrl url(address.trimmed(), QUrl::StrictMode);
    if (!url.isValid() || url.scheme().compare(QStringLiteral("https"), Qt::CaseInsensitive)
        || url.host().isEmpty() || !url.userInfo().isEmpty()
        || url.hasQuery() || url.hasFragment())
        return QUrl();
    url = url.adjusted(QUrl::NormalizePathSegments);
    QString path = url.path();
    if (!path.endsWith(QLatin1Char('/')))
        path += QLatin1Char('/');
    url.setPath(path);
    return url;
}

bool urlWithinBase(const QUrl &url, const QUrl &base)
{
    return url.isValid() && url.scheme().compare(QStringLiteral("https"), Qt::CaseInsensitive) == 0
        && url.host().compare(base.host(), Qt::CaseInsensitive) == 0
        && url.port(443) == base.port(443) && url.userInfo().isEmpty()
        && !url.hasFragment()
        && url.adjusted(QUrl::NormalizePathSegments).path(QUrl::FullyEncoded)
               .startsWith(base.path(QUrl::FullyEncoded));
}

bool safeRelativePath(const QString &path)
{
    if (path.isEmpty() || path.startsWith(QLatin1Char('/'))
        || path.endsWith(QLatin1Char('/')) || path.contains(QLatin1Char('\\')))
        return false;
    const QStringList segments = path.split(QLatin1Char('/'));
    for (const QString &segment : segments) {
        if (segment.isEmpty() || segment == QStringLiteral(".")
            || segment == QStringLiteral(".."))
            return false;
        for (QChar ch : segment) {
            if (ch.isNull() || ch.category() == QChar::Other_Control)
                return false;
        }
    }
    return true;
}

bool safeRemoteName(const QString &name)
{
    if (name.isEmpty() || name.trimmed() != name || name == QStringLiteral(".")
        || name == QStringLiteral("..") || name.contains(QLatin1Char('/'))
        || name.contains(QLatin1Char('\\')))
        return false;
    for (QChar ch : name) {
        if (ch.isNull() || ch.category() == QChar::Other_Control)
            return false;
    }
    return true;
}

bool decodeProfileAvatar(const QByteArray &data, const QByteArray &contentType,
                         QImage *image)
{
    if (!image || data.isEmpty() || data.size() > 2 * 1024 * 1024)
        return false;

    const QByteArray mimeType = contentType.split(';').first().trimmed().toLower();
    if (mimeType != "image/png" && mimeType != "image/jpeg"
        && mimeType != "image/webp")
        return false;

    QBuffer buffer;
    buffer.setData(data);
    if (!buffer.open(QIODevice::ReadOnly))
        return false;
    QImageReader reader(&buffer);
    reader.setAutoTransform(true);
    const QByteArray format = reader.format().toLower();
    if (format != "png" && format != "jpeg" && format != "jpg"
        && format != "webp")
        return false;
    const QSize dimensions = reader.size();
    if (!dimensions.isValid() || dimensions.width() > 2048
        || dimensions.height() > 2048)
        return false;
    QImage decoded = reader.read();
    if (decoded.isNull())
        return false;
    *image = decoded.scaled(QSize(256, 256), Qt::KeepAspectRatio,
                            Qt::SmoothTransformation);
    return !image->isNull();
}

bool isConnectionFailure(QNetworkReply::NetworkError error)
{
    return error == QNetworkReply::ConnectionRefusedError
        || error == QNetworkReply::RemoteHostClosedError
        || error == QNetworkReply::HostNotFoundError
        || error == QNetworkReply::TimeoutError
        || error == QNetworkReply::TemporaryNetworkFailureError
        || error == QNetworkReply::NetworkSessionFailedError;
}

QString sharedActionName(SyncPlanner::Action action)
{
    switch (action) {
    case SyncPlanner::CreatePlaceholder: return QStringLiteral("create-placeholder");
    case SyncPlanner::CreatePinnedPlaceholder: return QStringLiteral("download-pinned");
    case SyncPlanner::AdoptPlaceholder: return QStringLiteral("adopt-placeholder");
    case SyncPlanner::UpdatePlaceholder: return QStringLiteral("update-placeholder");
    case SyncPlanner::Download: return QStringLiteral("download");
    case SyncPlanner::Upload: return QStringLiteral("upload");
    case SyncPlanner::DeleteLocal: return QStringLiteral("delete-local");
    case SyncPlanner::DeleteRemote: return QStringLiteral("delete-remote");
    case SyncPlanner::RemoveMissingRecord: return QStringLiteral("remove-missing-record");
    case SyncPlanner::RestoreRemoteAfterConflict: return QStringLiteral("restore-remote-conflict");
    case SyncPlanner::RestoreLocalAfterConflict: return QStringLiteral("restore-local-conflict");
    case SyncPlanner::PreserveBothAfterConflict: return QStringLiteral("preserve-both-conflict");
    case SyncPlanner::Conflict: return QStringLiteral("conflict");
    case SyncPlanner::CreateLocalDirectory: return QStringLiteral("create-local-directory");
    case SyncPlanner::AdoptDirectory: return QStringLiteral("adopt-directory");
    case SyncPlanner::CreateRemoteDirectory: return QStringLiteral("create-remote-directory");
    case SyncPlanner::DeleteLocalDirectory: return QStringLiteral("delete-local-directory");
    case SyncPlanner::DeleteRemoteDirectory: return QStringLiteral("delete-remote-directory");
    case SyncPlanner::RemoveMissingDirectoryRecord: return QStringLiteral("remove-missing-directory-record");
    }
    return QString();
}

} // namespace

NextcloudClient::NextcloudClient(QObject *parent, QNetworkAccessManager *network)
    : QObject(parent),
      m_network(network ? network : new QNetworkAccessManager(this)),
      m_profileAvatarImage(std::make_shared<ProfileAvatarData>()),
      m_profileAvatarImageProvider(new ProfileAvatarImageProvider(m_profileAvatarImage)),
      m_backgroundTask(QStringLiteral("NextcloudSync"), this),
      m_requestId(0),
      m_busy(false),
      m_authenticated(false),
      m_restoreOffline(false),
      m_syncing(false),
      m_offlineLoginAllowed(false),
      m_secureStoreAlreadyOpened(false),
      m_secureStorePasswordVerified(false),
      m_persistentFeaturesAvailable(false),
      m_serverConnected(false),
      m_connectionProbeInFlight(false),
      m_tokenLogin(false),
      m_resuming(false),
      m_isBackgroundSync(false),
      m_backgroundSyncing(false),
      m_backgroundRefreshEmitted(false),
      m_fileOperationInProgress(false),
      m_scheduleRequested(false),
      m_backgroundTaskState(RuntimeManager::Task::Unknown)
{
    m_openPreparationPool.setMaxThreadCount(2);
    m_cacheRoot = QDir(Aurora::Application::filesDir(false).path())
        .filePath(QStringLiteral("NextcloudFiles"));
    const QString homeDir = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
    if (!homeDir.isEmpty())
        m_sharedRoot = QDir(homeDir).filePath(QStringLiteral("Public/AuroOo"));
    m_backgroundSyncDeadline.setSingleShot(true);
    connect(&m_backgroundSyncDeadline, &QTimer::timeout,
            this, &NextcloudClient::backgroundSyncTimedOut);
    m_pinReconcileTimer.setSingleShot(true);
    connect(&m_pinReconcileTimer, &QTimer::timeout, this, [this]() {
        if (onlineReady() && m_persistentFeaturesAvailable && !m_syncing) {
            if (m_sharedScanBusy || m_sharedApplyPending)
                m_pinReconcileTimer.start(1000);
            else
                previewSharedSync();
        }
    });
    m_openMaterializeTimer.setSingleShot(true);
    connect(&m_openMaterializeTimer, &QTimer::timeout, this, [this]() {
        if (!m_openMaterializeRequested || !m_authenticated || !onlineReady()
            || !m_persistentFeaturesAvailable)
            return;
        if (m_syncing || m_sharedScanBusy || m_sharedApplyPending
            || m_fileOperationInProgress || m_backgroundSyncing) {
            m_openMaterializeTimer.start(1000);
            return;
        }
        QLockFile lock(QDir(m_cacheRoot).filePath(QStringLiteral("sync.lock")));
        if (!lock.tryLock()) {
            if (lock.error() == QLockFile::LockFailedError)
                m_openMaterializeTimer.start(1000);
            else
                setErrorMessage(tr("The file operation lock could not be checked."));
            return;
        }
        lock.unlock();
        m_openMaterializeRequested = false;
        previewSharedSync();
    });
    m_reconnectTimer.setSingleShot(true);
    m_reconnectTimer.setInterval(60000);
    connect(&m_reconnectTimer, &QTimer::timeout, this, &NextcloudClient::retryConnection);
    connect(this, &NextcloudClient::onlineReadyChanged, this, [this]() {
        if (onlineReady() && !m_pendingOpenUri.isEmpty())
            QTimer::singleShot(0, this, &NextcloudClient::startPendingPlaceholder);
        if (onlineReady() && m_openMaterializeRequested)
            m_openMaterializeTimer.start(0);
    });
    m_backgroundProgressTimer.setInterval(1000);
    connect(&m_backgroundProgressTimer, &QTimer::timeout,
            this, &NextcloudClient::readBackgroundProgress);
    connect(&m_backgroundTask, &RuntimeManager::Task::stateChanged, this,
            [this](RuntimeManager::Task::State state) {
        if (state == RuntimeManager::Task::NotRunning) {
            m_scheduleRequested = false;
            m_scheduleMigrationPending = false;
        }
        updateBackgroundTaskState(state);
        if (state == RuntimeManager::Task::Waiting && m_scheduleRequested
            && m_authenticated && !m_accountId.isEmpty()) {
            QSettings settings;
            settings.setValue(accountSetting(QStringLiteral("offline/backgroundScheduleVersion")),
                              kBackgroundScheduleVersion);
            settings.sync();
            if (settings.status() != QSettings::NoError)
                qWarning("Could not save the background schedule version.");
        }
        if ((state == RuntimeManager::Task::NotRunning
             || state == RuntimeManager::Task::Waiting)
            && onlineReady() && !m_isBackgroundSync)
            configureBackgroundTask();
        if (!m_authenticated || !m_persistentFeaturesAvailable
            || (state != RuntimeManager::Task::Waiting
                && state != RuntimeManager::Task::Running)) {
            return;
        }
        if (!m_scheduleWarning.isEmpty()
            && m_secureStorageWarning == m_scheduleWarning)
            setSecureStorageWarning(QString());
        m_scheduleWarning.clear();
    });
}

NextcloudClient::~NextcloudClient() = default;

bool NextcloudClient::busy() const
{
    return m_busy;
}

bool NextcloudClient::authenticated() const
{
    return m_authenticated;
}

QString NextcloudClient::profileDisplayName() const
{
    return m_profileDisplayName;
}

QUrl NextcloudClient::profileAvatarUrl() const
{
    return m_profileAvatarUrl;
}

QQuickImageProvider *NextcloudClient::takeProfileAvatarImageProvider()
{
    return m_profileAvatarImageProvider.take();
}

void NextcloudClient::resetProfile(const QString &fallbackName)
{
    ++m_profileRequestId;
    const QPointer<QNetworkReply> infoReply = m_profileInfoReply;
    const QPointer<QNetworkReply> avatarReply = m_profileAvatarReply;
    m_profileInfoReply.clear();
    m_profileAvatarReply.clear();
    if (infoReply)
        infoReply->abort();
    if (avatarReply)
        avatarReply->abort();

    m_profileDisplayName = fallbackName.trimmed();
    m_profileAvatarUrl = QUrl();
    {
        QMutexLocker lock(&m_profileAvatarImage->mutex);
        m_profileAvatarImage->image = QImage();
        m_profileAvatarImage->id.clear();
    }
    emit profileChanged();
}

void NextcloudClient::loadProfile()
{
    if (!m_authenticated || m_accountId.isEmpty() || m_authorizationHeader.isEmpty())
        return;

    const QString davSuffix = QStringLiteral("remote.php/dav/");
    QString basePath = m_davUrl.path();
    if (!basePath.endsWith(davSuffix))
        return;
    basePath.chop(davSuffix.size());

    const quint64 profileRequestId = m_profileRequestId;
    const QString accountId = m_accountId;
    const QUrl serverUrl = m_davUrl;
    const auto currentRequest = [this, profileRequestId, accountId, serverUrl]() {
        return profileRequestId == m_profileRequestId && accountId == m_accountId
            && serverUrl == m_davUrl && m_authenticated;
    };
    const auto makeRequest = [this](const QUrl &url) {
        QNetworkRequest request(url);
        request.setRawHeader("Authorization", m_authorizationHeader);
        request.setRawHeader("OCS-APIRequest", "true");
        request.setRawHeader("Accept", "application/json, image/png, image/jpeg, image/webp");
        request.setRawHeader("Cache-Control", "no-store");
        request.setAttribute(QNetworkRequest::FollowRedirectsAttribute, false);
        return request;
    };

    QUrl userInfoUrl = m_davUrl;
    userInfoUrl.setPath(basePath + QStringLiteral("ocs/v2.php/cloud/user"));
    userInfoUrl.setQuery(QStringLiteral("format=json"));
    if (isTrustedUrl(userInfoUrl)) {
        QNetworkReply *reply = m_network->get(makeRequest(userInfoUrl));
        m_profileInfoReply = reply;
        m_replies.append(reply);
        const QSharedPointer<QByteArray> body(new QByteArray);
        connect(reply, &QNetworkReply::readyRead, this, [reply, body]() {
            body->append(reply->readAll());
            if (body->size() > 64 * 1024)
                reply->abort();
        });
        QTimer::singleShot(15000, reply, [reply]() {
            if (reply->isRunning())
                reply->abort();
        });
        connect(reply, &QNetworkReply::finished, this,
                [this, reply, body, currentRequest]() {
            m_replies.removeAll(reply);
            if (m_profileInfoReply == reply)
                m_profileInfoReply.clear();
            body->append(reply->readAll());
            bool loaded = false;
            if (currentRequest() && body->size() <= 64 * 1024
                && reply->error() == QNetworkReply::NoError
                && reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200) {
                QJsonParseError parseError;
                const QJsonObject ocs = QJsonDocument::fromJson(*body, &parseError)
                                            .object().value(QStringLiteral("ocs")).toObject();
                const QJsonObject meta = ocs.value(QStringLiteral("meta")).toObject();
                const QJsonObject data = ocs.value(QStringLiteral("data")).toObject();
                if (parseError.error == QJsonParseError::NoError
                    && meta.value(QStringLiteral("status")).toString()
                        .compare(QStringLiteral("ok"), Qt::CaseInsensitive) == 0) {
                    QString displayName = data.value(QStringLiteral("display-name")).toString();
                    if (displayName.trimmed().isEmpty())
                        displayName = data.value(QStringLiteral("displayname")).toString();
                    QString sanitizedName;
                    for (QChar character : displayName) {
                        if (character.category() != QChar::Other_Control
                            && !character.isNull())
                            sanitizedName.append(character);
                    }
                    sanitizedName = sanitizedName.trimmed().left(128);
                    if (!sanitizedName.isEmpty()) {
                        if (m_persistentFeaturesAvailable) {
                            QSettings settings;
                            settings.setValue(accountSetting(QStringLiteral("appBar/displayName")),
                                              sanitizedName);
                            settings.sync();
                            if (settings.status() != QSettings::NoError)
                                qWarning("Could not save the account display name cache.");
                        }
                        if (m_profileDisplayName != sanitizedName) {
                            m_profileDisplayName = sanitizedName;
                            emit profileChanged();
                        }
                    }
                    loaded = !sanitizedName.isEmpty();
                }
            }
            if (currentRequest() && !loaded)
                qWarning("Could not load the Nextcloud account display name.");
            reply->deleteLater();
        });
    }

    QString collectionPath = m_collectionUrl.path();
    const int filesIndex = collectionPath.lastIndexOf(QStringLiteral("/files/"));
    QString userId = filesIndex < 0 ? QString()
        : collectionPath.mid(filesIndex + QStringLiteral("/files/").size());
    if (userId.endsWith(QLatin1Char('/')))
        userId.chop(1);
    if (!safeRemoteName(userId))
        return;

    QUrl avatarUrl = m_davUrl;
    avatarUrl.setPath(basePath + QStringLiteral("index.php/avatar/")
                      + userId + QStringLiteral("/64"));
    if (!isTrustedUrl(avatarUrl))
        return;
    QNetworkRequest avatarRequest = makeRequest(avatarUrl);
    avatarRequest.setRawHeader("Accept", "image/png, image/jpeg, image/webp");
    QNetworkReply *reply = m_network->get(avatarRequest);
    m_profileAvatarReply = reply;
    m_replies.append(reply);
    const QSharedPointer<QByteArray> body(new QByteArray);
    connect(reply, &QNetworkReply::readyRead, this, [reply, body]() {
        body->append(reply->readAll());
        if (body->size() > 2 * 1024 * 1024)
            reply->abort();
    });
    QTimer::singleShot(15000, reply, [reply]() {
        if (reply->isRunning())
            reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, body, currentRequest]() {
        m_replies.removeAll(reply);
        if (m_profileAvatarReply == reply)
            m_profileAvatarReply.clear();
        body->append(reply->readAll());
        bool loaded = false;
        const int status = reply->attribute(
            QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (currentRequest() && body->size() <= 2 * 1024 * 1024
            && reply->error() == QNetworkReply::NoError
            && (status == 200 || status == 201)) {
            QImage image;
            const QByteArray contentType = reply->header(
                QNetworkRequest::ContentTypeHeader).toByteArray();
            if (decodeProfileAvatar(*body, contentType, &image)) {
                ++m_profileAvatarRevision;
                const QString imageId = QStringLiteral("avatar-%1").arg(m_profileAvatarRevision);
                {
                    QMutexLocker lock(&m_profileAvatarImage->mutex);
                    m_profileAvatarImage->image = image;
                    m_profileAvatarImage->id = imageId;
                }
                m_profileAvatarUrl = QUrl(
                    QStringLiteral("image://profile-avatar/") + imageId);
                loaded = true;
                emit profileChanged();
            }
        }
        if (currentRequest() && !loaded)
            qWarning("Could not load the Nextcloud account avatar.");
        reply->deleteLater();
    });
}

bool NextcloudClient::onlineReady() const
{
    return m_authenticated && !m_restoreOffline;
}

QString NextcloudClient::sessionNotice() const
{
    return m_sessionNotice;
}

QString NextcloudClient::errorMessage() const
{
    return m_errorMessage;
}

QVariantList NextcloudClient::files() const
{
    return filesForPath(QString());
}

bool NextcloudClient::syncing() const
{
    return m_syncing;
}

QString NextcloudClient::syncStatus() const
{
    return m_syncStatus;
}

QString NextcloudClient::sharedSyncError() const
{
    if (m_accountId.isEmpty())
        return QString();
    return QSettings().value(accountSetting(QStringLiteral("shared/checkError"))).toString();
}

bool NextcloudClient::sharedReviewRequired() const
{
    return !m_accountId.isEmpty() && QSettings().value(
        accountSetting(QStringLiteral("shared/detectedChanges"))).toInt() > 0;
}

QString NextcloudClient::lastSync() const
{
    return m_lastSync;
}

QVariantList NextcloudClient::recentFiles() const
{
    struct RecentFile {
        QVariantMap data;
        QDateTime modified;
    };

    QList<RecentFile> candidates;
    QSet<QString> seenPaths;
    for (auto directory = m_directoryCache.constBegin();
         directory != m_directoryCache.constEnd(); ++directory) {
        const QVariantList entries = directory.value().toList();
        for (const QVariant &entry : entries) {
            QVariantMap file = entry.toMap();
            const QString path = file.value(QStringLiteral("path")).toString();
            if (path.isEmpty() || file.value(QStringLiteral("isDirectory")).toBool()
                || seenPaths.contains(path)) {
                continue;
            }

            const QString modifiedText =
                file.value(QStringLiteral("modified")).toString();
            QDateTime modified = QDateTime::fromString(
                modifiedText, Qt::RFC2822Date);
            if (!modified.isValid())
                modified = QDateTime::fromString(modifiedText, Qt::ISODate);
            if (!modified.isValid())
                continue;

            seenPaths.insert(path);
            candidates.append(RecentFile{file, modified});
        }
    }

    std::sort(candidates.begin(), candidates.end(),
              [](const RecentFile &left, const RecentFile &right) {
        return left.modified > right.modified;
    });

    QVariantList result;
    const int count = qMin(candidates.size(), 3);
    for (int i = 0; i < count; ++i)
        result.append(candidates.at(i).data);
    return result;
}

bool NextcloudClient::serverConnected() const
{
    return m_serverConnected;
}

QString NextcloudClient::lastConnection() const
{
    return m_lastConnection.isValid()
        ? QLocale().toString(m_lastConnection.toLocalTime(), QLocale::ShortFormat)
        : QString();
}

bool NextcloudClient::persistentFeaturesAvailable() const
{
    return m_persistentFeaturesAvailable;
}

bool NextcloudClient::hasOfflinePins() const
{
    return !pinMap().isEmpty();
}

QString NextcloudClient::secureStorageWarning() const
{
    return m_secureStorageWarning;
}

QVariantMap NextcloudClient::downloadProgress() const
{
    QVariantMap progress = m_downloadProgress;
    for (auto it = m_openDownloadProgress.cbegin(); it != m_openDownloadProgress.cend(); ++it)
        progress.insert(it.key(), it.value());
    return progress;
}

QVariantMap NextcloudClient::backgroundDownloadProgress() const
{
    return m_backgroundDownloadProgress;
}

bool NextcloudClient::backgroundSyncing() const
{
    return m_backgroundSyncing;
}

bool NextcloudClient::offlineListSynced() const
{
    if (m_accountId.isEmpty())
        return false;
    QSettings settings;
    if (settings.value(accountSetting(QStringLiteral("offline/pinsDirty")), false).toBool()
        || settings.value(accountSetting(QStringLiteral("offline/syncInProgress")), false).toBool())
        return false;
    return pinMap().isEmpty()
        || settings.value(accountSetting(QStringLiteral("offline/syncComplete")), false).toBool();
}

bool NextcloudClient::offlineSyncFailed() const
{
    return !m_accountId.isEmpty() && QSettings().value(
        accountSetting(QStringLiteral("offline/syncFailed")), false).toBool();
}

bool NextcloudClient::fileOperationInProgress() const
{
    return m_fileOperationInProgress;
}

QVariantMap NextcloudClient::uploadProgress() const
{
    return m_uploadProgress;
}

QVariantMap NextcloudClient::storageQuota() const
{
    return m_storageQuota;
}

QString NextcloudClient::lastActiveDirectory() const
{
    if (m_accountId.isEmpty())
        return QString();
    const QString path = QSettings().value(
        accountSetting(QStringLiteral("browser/lastActiveDirectory"))).toString();
    return path.isEmpty() || safeRelativePath(path) ? path : QString();
}

void NextcloudClient::setLastActiveDirectory(const QString &path)
{
    if (!m_authenticated || m_accountId.isEmpty()
        || (!path.isEmpty() && !safeRelativePath(path))) {
        setErrorMessage(tr("The active folder could not be saved."));
        return;
    }
    if (path == lastActiveDirectory())
        return;
    QSettings settings;
    settings.setValue(accountSetting(QStringLiteral("browser/lastActiveDirectory")), path);
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        setErrorMessage(tr("The active folder could not be saved."));
        return;
    }
    emit lastActiveDirectoryChanged();
}

void NextcloudClient::requestCoverUpload()
{
    if (m_authenticated && requireOnline() && !m_fileOperationInProgress)
        emit coverUploadRequested();
}

QVariantList NextcloudClient::filesForPath(const QString &path) const
{
    QVariantList result = m_directoryCache.value(path).toList();
    const QVariantMap pins = pinMap();
    for (int i = 0; i < result.size(); ++i) {
        QVariantMap item = result.at(i).toMap();
        const QString itemPath = item.value(QStringLiteral("path")).toString();
        bool pinned = pins.contains(itemPath);
        if (!pinned) {
            for (auto it = pins.constBegin(); it != pins.constEnd(); ++it) {
                if (it.value().toBool() && pathIsWithin(itemPath, it.key())) {
                    pinned = true;
                    break;
                }
            }
        }
        item.insert(QStringLiteral("isPinned"), pinned);
        item.insert(QStringLiteral("isExplicitlyPinned"), pins.contains(itemPath));
        result[i] = item;
    }
    if (!m_uploadItem.isEmpty()
        && parentPath(m_uploadItem.value(QStringLiteral("path")).toString()) == path)
        result.append(m_uploadItem);
    return result;
}

bool NextcloudClient::isPinned(const QString &path) const
{
    const QVariantMap pins = pinMap();
    if (pins.contains(path))
        return true;
    for (auto it = pins.constBegin(); it != pins.constEnd(); ++it) {
        if (it.value().toBool() && pathIsWithin(path, it.key()))
            return true;
    }
    return false;
}

bool NextcloudClient::isExplicitlyPinned(const QString &path) const
{
    return pinMap().contains(path);
}

void NextcloudClient::browserLogin(const QString &serverAddress)
{
    if (m_delegatedBackgroundSync) {
        setErrorMessage(tr("Another file operation is already in progress."));
        return;
    }
    if (m_busy || m_syncing)
        return;
    const QUrl base = validatedBaseUrl(serverAddress);
    if (base.isEmpty()) {
        setErrorMessage(tr("Enter a valid HTTPS Nextcloud address."));
        return;
    }

    setErrorMessage(QString());
    setBusy(true);
    const quint64 requestId = ++m_requestId;
    QUrl endpoint(base);
    endpoint.setPath(base.path() + QStringLiteral("index.php/login/v2"));
    QNetworkRequest request(endpoint);
    request.setAttribute(QNetworkRequest::FollowRedirectsAttribute, false);
    request.setRawHeader("User-Agent", "NextcloudFiles-Aurora");
    QNetworkReply *reply = m_network->post(request, QByteArray());
    m_replies.append(reply);
    QTimer::singleShot(30000, reply, [reply]() {
        if (reply->isRunning())
            reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, base, requestId]() {
        m_replies.removeAll(reply);
        if (requestId != m_requestId) {
            reply->deleteLater();
            return;
        }
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QJsonObject result = QJsonDocument::fromJson(reply->readAll()).object();
        reply->deleteLater();
        const QJsonObject poll = result.value(QStringLiteral("poll")).toObject();
        const QUrl loginUrl(result.value(QStringLiteral("login")).toString(), QUrl::StrictMode);
        const QUrl pollUrl(poll.value(QStringLiteral("endpoint")).toString(), QUrl::StrictMode);
        const QByteArray token = poll.value(QStringLiteral("token")).toString().toUtf8();
        if (status != 200 || token.isEmpty() || !urlWithinBase(loginUrl, base)
            || !urlWithinBase(pollUrl, base) || pollUrl.hasQuery()) {
            setBusy(false);
            setErrorMessage(tr("Could not start browser sign-in. Please check the server address and try again."));
            return;
        }
        if (!QDesktopServices::openUrl(loginUrl)) {
            setBusy(false);
            setErrorMessage(tr("Could not open the browser."));
            return;
        }
        pollBrowserLogin(base, pollUrl, token,
                         QDateTime::currentMSecsSinceEpoch() + 20 * 60 * 1000,
                         requestId);
    });
}

void NextcloudClient::pollBrowserLogin(const QUrl &base, const QUrl &endpoint,
                                       const QByteArray &token,
                                       qint64 deadline, quint64 requestId)
{
    if (requestId != m_requestId)
        return;
    if (QDateTime::currentMSecsSinceEpoch() >= deadline) {
        setBusy(false);
        setErrorMessage(tr("Browser sign-in expired. Please try again."));
        return;
    }
    QNetworkRequest request(endpoint);
    request.setAttribute(QNetworkRequest::FollowRedirectsAttribute, false);
    request.setHeader(QNetworkRequest::ContentTypeHeader,
                      QStringLiteral("application/x-www-form-urlencoded"));
    request.setRawHeader("User-Agent", "NextcloudFiles-Aurora");
    QNetworkReply *reply = m_network->post(request, "token="
        + QUrl::toPercentEncoding(QString::fromUtf8(token)));
    m_replies.append(reply);
    QTimer::singleShot(30000, reply, [reply]() {
        if (reply->isRunning())
            reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, base, endpoint, token, deadline, requestId]() {
        m_replies.removeAll(reply);
        if (requestId != m_requestId) {
            reply->deleteLater();
            return;
        }
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QJsonObject result = QJsonDocument::fromJson(reply->readAll()).object();
        reply->deleteLater();
        if (status == 404) {
            QTimer::singleShot(2000, this, [this, base, endpoint, token, deadline, requestId]() {
                pollBrowserLogin(base, endpoint, token, deadline, requestId);
            });
            return;
        }
        const QUrl server = validatedBaseUrl(result.value(QStringLiteral("server")).toString());
        const QString username = result.value(QStringLiteral("loginName")).toString();
        const QString password = result.value(QStringLiteral("appPassword")).toString();
        if (status != 200 || server.isEmpty() || server != base
            || username.isEmpty() || password.isEmpty()) {
            setBusy(false);
            setErrorMessage(tr("Browser sign-in failed or returned an invalid response."));
            return;
        }
        QString failure;
        if (!TokenStore(tokenDirectory()).remove(&failure)) {
            setBusy(false);
            setErrorMessage(failure);
            return;
        }
        setBusy(false);
        authenticate(server.toString(), username, password, QString(), true, false);
    });
}

void NextcloudClient::cancelBrowserLogin()
{
    if (m_delegatedBackgroundSync)
        return;
    ++m_requestId;
    const QList<QNetworkReply *> replies = m_replies;
    m_replies.clear();
    for (QNetworkReply *reply : replies)
        reply->abort();
    setBusy(false);
}

void NextcloudClient::resumeLogin()
{
    if (m_delegatedBackgroundSync)
        return;
    if (m_busy || m_syncing)
        return;
    TokenStore store(tokenDirectory());
    if (!store.exists())
        return;
    QString failure;
    QJsonObject credentials;
    const QUrl oldDavUrl = m_davUrl;
    const QUrl oldCollectionUrl = m_collectionUrl;
    const QString oldUsername = m_pendingUsername;
    const QByteArray oldAuthorization = m_authorizationHeader;
    if (!store.load(&credentials, &failure) || !loadCredentials(tokenDirectory())) {
        const QString message = failure.isEmpty() ? tr("The saved sign-in is invalid.") : failure;
        if (m_authenticated)
            setSessionNotice(message);
        else
            setErrorMessage(message);
        return;
    }
    if (m_authenticated && m_collectionUrl != oldCollectionUrl) {
        m_davUrl = oldDavUrl;
        m_collectionUrl = oldCollectionUrl;
        m_pendingUsername = oldUsername;
        m_authorizationHeader = oldAuthorization;
        setSessionNotice(tr("The saved account no longer matches the server. Sign in again."));
        return;
    }
    QString path = m_davUrl.path();
    const QString suffix = QStringLiteral("remote.php/dav/");
    if (!path.endsWith(suffix)) {
        setErrorMessage(tr("The saved sign-in is invalid."));
        return;
    }
    path.chop(suffix.size());
    QUrl server = m_davUrl;
    server.setPath(path);
    authenticate(server.toString(), m_pendingUsername,
                 credentials.value(QStringLiteral("password")).toString(),
                 QString(), true, true);
}

void NextcloudClient::retryConnection()
{
    if (m_authenticated && m_restoreOffline && !m_busy)
        resumeLogin();
}

void NextcloudClient::login(const QString &serverAddress,
                            const QString &username,
                            const QString &password,
                            const QString &vaultPassword)
{
    if (m_delegatedBackgroundSync) {
        setErrorMessage(tr("Another file operation is already in progress."));
        return;
    }
    if (m_busy || m_syncing)
        return;
    QString failure;
    if (!TokenStore(tokenDirectory()).remove(&failure)) {
        setErrorMessage(failure);
        return;
    }
    authenticate(serverAddress, username, password, vaultPassword, false, false);
}

void NextcloudClient::authenticate(const QString &serverAddress,
                                   const QString &username,
                                   const QString &password,
                                   const QString &vaultPassword,
                                   bool tokenLogin, bool resuming)
{
    if (m_busy || m_syncing)
        return;

    const bool resumeExisting = resuming && m_authenticated && !m_accountId.isEmpty();
    cancelIndependentOpens();
    setErrorMessage(QString());
    if (!resuming)
        setAuthenticated(false);
    setRestoreOffline(resuming);
    m_reconnectTimer.stop();
    if (!resuming)
        setSessionNotice(QString());
    if (!resumeExisting) {
        m_openAfterReviewPath.clear();
        m_accountId.clear();
        m_directoryCache.clear();
        m_cachedDirectories = QJsonObject();
    }
    m_activeDownloads.clear();
    m_downloadProgress.clear();
    m_uploadItem.clear();
    m_uploadProgress.clear();
    emit uploadProgressChanged();
    setFileOperationInProgress(false);
    m_mutationLock.reset();
    m_storageQuota.clear();
    m_quotaRequestInFlight = false;
    m_quotaRefreshPending = false;
    emit storageQuotaChanged();
    emit lastActiveDirectoryChanged();
    emit downloadProgressChanged();
    m_lastConnection = QDateTime();
    emit recentFilesChanged();
    emit connectionStatusChanged();
    emit pinsChanged();
    setPersistentFeaturesAvailable(false);
    setSecureStorageWarning(QString());
    m_tokenLogin = tokenLogin;
    m_resuming = resuming;
    m_offlineLoginAllowed = false;
    m_pendingUsername = username.trimmed();
    resetProfile(m_pendingUsername);
    m_pendingPassword = password;

    if (m_pendingUsername.isEmpty() || password.isEmpty()
        || m_pendingUsername.contains(QLatin1Char(':'))
        || m_pendingUsername.contains(QLatin1Char('/'))
        || m_pendingUsername.contains(QLatin1Char('\\'))
        || m_pendingUsername == QStringLiteral(".")
        || m_pendingUsername == QStringLiteral("..")) {
        setErrorMessage(tr("Enter a valid username and app password."));
        m_pendingPassword.clear();
        return;
    }

    QUrl serverUrl(serverAddress.trimmed(), QUrl::StrictMode);
    if (!serverUrl.isValid()
        || serverUrl.scheme().compare(QStringLiteral("https"), Qt::CaseInsensitive) != 0
        || serverUrl.host().isEmpty()
        || !serverUrl.userInfo().isEmpty()
        || serverUrl.hasQuery()
        || serverUrl.hasFragment()) {
        setErrorMessage(tr("Enter a valid HTTPS Nextcloud address."));
        m_pendingPassword.clear();
        return;
    }

    QString path = serverUrl.path();
    if (!path.endsWith(QLatin1Char('/')))
        path += QLatin1Char('/');
    path += QStringLiteral("remote.php/dav/");
    serverUrl.setPath(path);
    m_davUrl = serverUrl;
    m_collectionUrl = QUrl();
    m_authorizationHeader = "Basic "
        + (m_pendingUsername.toUtf8() + ':' + password.toUtf8()).toBase64();

    QString storageFailure;
    if (tokenLogin) {
        setPersistentFeaturesAvailable(true);
    } else if (vaultPassword.isEmpty()) {
        disablePersistentFeatures(tr("This sign-in method does not save credentials."));
    } else if (!openSecureStore(vaultPassword, &storageFailure)) {
        disablePersistentFeatures(storageFailure);
    } else if (m_secureStoreAlreadyOpened && !m_secureStorePasswordVerified) {
        disablePersistentFeatures(
            tr("Aurora secure storage is already open, but the entered vault "
               "password could not be verified."));
    } else {
        setPersistentFeaturesAvailable(true);
    }

    const QUrl requestedServer = m_davUrl;
    const QByteArray requestedAuthorization = m_authorizationHeader;
    const QString requestedUsername = m_pendingUsername;
    if (resuming) {
        m_offlineLoginAllowed = loadCredentials(tokenDirectory())
            && m_davUrl == requestedServer
            && m_pendingUsername == requestedUsername
            && m_authorizationHeader == requestedAuthorization
            && (resumeExisting || selectAccount());
    } else if (!tokenLogin && m_persistentFeaturesAvailable
        && !m_secureStoreRoot.isEmpty()
        && QFileInfo(credentialsPath()).isFile()
        && loadCredentials(m_secureStoreRoot)) {
        m_offlineLoginAllowed = m_davUrl == requestedServer
            && m_pendingUsername == requestedUsername
            && m_authorizationHeader == requestedAuthorization;
    } else {
        m_offlineLoginAllowed = false;
    }
    if (!m_offlineLoginAllowed) {
        m_davUrl = requestedServer;
        m_collectionUrl = QUrl();
        m_pendingUsername = requestedUsername;
        m_authorizationHeader = requestedAuthorization;
    } else if (resuming && resumeExisting) {
        loadCachedAppBarData();
    }

    setBusy(true);
    ++m_requestId;
    if (resuming && m_offlineLoginAllowed) {
        setSessionNotice(tr("Restoring sign-in. Showing saved folders."));
        setAuthenticated(true);
        emit filesChanged();
        emit directoryChanged(QString());
    }
    sendRequest(m_davUrl, "PROPFIND", kPrincipalBody, "0",
                [this](QNetworkReply *reply) {
        const int status = reply->attribute(
            QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QString failure;
        if (status == 401 || status == 403) {
            if (m_resuming) {
                m_backgroundTask.stop(RuntimeManager::Task::StopFlag::Disable,
                                      [](const RuntimeManager::Error &) {});
                m_scheduleRequested = false;
            }
            failure = m_resuming
                ? tr("The saved sign-in was rejected or expired. Sign in again.")
                : tr("Sign-in failed. Check your username and app password.");
        } else if (status >= 300 && status < 400) {
            failure = tr("Nextcloud redirected the request. Use its HTTPS address directly.");
        } else if (reply->error() != QNetworkReply::NoError) {
            if (m_resuming && m_offlineLoginAllowed) {
                finishLogin(false, reply->errorString());
                m_reconnectTimer.start();
                return;
            }
            if (m_offlineLoginAllowed) {
                finishOfflineLogin();
                return;
            }
            failure = reply->errorString();
        } else if (status != 200 && status != 207) {
            failure = tr("Nextcloud returned HTTP %1.").arg(status);
        } else {
            QString userId;
            if (!parseCurrentUserId(reply->readAll(), &userId, &failure)) {
                if (failure.isEmpty())
                    failure = tr("Could not resolve the account's WebDAV user ID.");
            } else {
                QString collectionPath = m_davUrl.path();
                if (!collectionPath.endsWith(QLatin1Char('/')))
                    collectionPath += QLatin1Char('/');
                collectionPath += QStringLiteral("files/") + userId + QLatin1Char('/');
                QUrl resolvedCollection = m_davUrl;
                resolvedCollection.setPath(collectionPath);
                if (m_resuming && m_offlineLoginAllowed
                    && resolvedCollection != m_collectionUrl) {
                    finishLogin(false, tr("The saved account no longer matches the server. Sign in again."));
                    return;
                }
                m_collectionUrl = resolvedCollection;
                if (!(m_resuming && m_offlineLoginAllowed) && !selectAccount()) {
                    finishLogin(false, m_errorMessage.isEmpty()
                                ? tr("Could not open private account storage.") : m_errorMessage);
                    return;
                }
                loadLoginRoot();
                return;
            }
        }
        finishLogin(false, failure);
    });
}

void NextcloudClient::loadLoginRoot()
{
    sendRequest(remoteUrl(QString(), true), "PROPFIND", kListingBody, "1",
                [this](QNetworkReply *reply) {
        const int status = reply->attribute(
            QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QString failure;
        QVariantList rootFiles;
        if (status == 401 || status == 403) {
            if (m_resuming) {
                m_backgroundTask.stop(RuntimeManager::Task::StopFlag::Disable,
                                      [](const RuntimeManager::Error &) {});
                m_scheduleRequested = false;
            }
            failure = m_resuming
                ? tr("The saved sign-in was rejected or expired. Sign in again.")
                : tr("Sign-in failed. Check your username and app password.");
        } else if (status == 404) {
            failure = tr("Nextcloud could not open the account's files folder.");
        } else if (status >= 300 && status < 400) {
            failure = tr("Nextcloud redirected the request. Use its HTTPS address directly.");
        } else if (reply->error() != QNetworkReply::NoError) {
            if (m_resuming && m_offlineLoginAllowed) {
                finishLogin(false, reply->errorString());
                m_reconnectTimer.start();
                return;
            }
            if (m_offlineLoginAllowed) {
                finishOfflineLogin();
                return;
            }
            failure = reply->errorString();
        } else if (status != 200 && status != 207) {
            failure = tr("Nextcloud returned HTTP %1.").arg(status);
        } else if (!parseFiles(reply->readAll(), QString(), &rootFiles, &failure)) {
            if (failure.isEmpty())
                failure = tr("Nextcloud returned an invalid WebDAV file listing.");
        } else {
            const bool listingSaved = saveDirectoryListing(QString(), rootFiles);
            if (!listingSaved) {
                m_directoryCache.insert(QString(), rootFiles);
                emit recentFilesChanged();
            }
            finishLogin(true);
            if (!listingSaved)
                setErrorMessage(tr("The root listing could not be saved to private app storage."));
            return;
        }
        finishLogin(false, failure);
    });
}

void NextcloudClient::finishLogin(bool success, const QString &failure)
{
    setBusy(false);

    if (!success) {
        m_pendingPassword.clear();
        if (m_resuming && m_offlineLoginAllowed && m_authenticated) {
            setRestoreOffline(true);
            setServerConnected(false);
            setSessionNotice(tr("Could not restore sign-in: %1. Showing saved folders and offline files.")
                             .arg(failure));
            return;
        }
        m_authorizationHeader.clear();
        setAuthenticated(false);
        setErrorMessage(failure);
        return;
    }

    if (m_persistentFeaturesAvailable && !saveCredentials()) {
        m_backgroundTask.stop(RuntimeManager::Task::StopFlag::Disable,
                              [](const RuntimeManager::Error &) {});
        setPersistentFeaturesAvailable(false);
        setSecureStorageWarning(tr("Credentials could not be saved. This session is "
                                   "online only; offline pinning and sync are disabled."));
    }

    m_pendingPassword.clear();
    setRestoreOffline(false);
    setSessionNotice(QString());
    setErrorMessage(QString());
    setAuthenticated(true);
    loadProfile();
    if (!m_persistentFeaturesAvailable)
        setSyncStatus(tr("Online only; credentials are not saved."));
    emit filesChanged();
    emit directoryChanged(QString());
    if (m_resuming)
        emit listingRefreshRequested();
    if (m_persistentFeaturesAvailable) {
        configureBackgroundTask();
        readBackgroundSharedStatus();
        emit sharedScanChanged();
        const QString cacheRoot = m_cacheRoot;
        const quint64 requestId = m_requestId;
        auto *watcher = new QFutureWatcher<bool>(this);
        connect(watcher, &QFutureWatcher<bool>::finished, this, [this, watcher, requestId]() {
            const bool pending = watcher->result();
            watcher->deleteLater();
            if (requestId == m_requestId && pending && m_authenticated) {
                m_openMaterializeRequested = true;
                m_openMaterializeTimer.start(0);
            }
        });
        watcher->setFuture(QtConcurrent::run([cacheRoot]() {
            const QDir records(QDir(cacheRoot).filePath(QStringLiteral("independent-copies")));
            const QStringList names = records.entryList(QStringList() << QStringLiteral("*.json"),
                                                        QDir::Files | QDir::Hidden);
            for (const QString &name : names) {
                QFile file(records.filePath(name));
                if (!file.open(QIODevice::ReadOnly))
                    return true;
                const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
                if (!document.isObject()
                    || document.object().value(QStringLiteral("materialize")).toBool(true))
                    return true;
            }
            return false;
        }));
        if (!QFileInfo::exists(m_sharedRoot)
            || QSettings().value(accountSetting(QStringLiteral("offline/pinsDirty")),
                                 false).toBool())
            queuePinReconciliation();
    }
}

void NextcloudClient::finishOfflineLogin()
{
    setBusy(false);
    m_pendingPassword.clear();
    setErrorMessage(QString());
    setSyncStatus(tr("Offline: showing saved folders; sync will resume when connected."));
    setAuthenticated(true);
    emit filesChanged();
    emit directoryChanged(QString());
}

void NextcloudClient::logout()
{
    QString removalError;
    if (!m_secureStoreRoot.isEmpty() && QFileInfo::exists(credentialsPath())
        && !QFile::remove(credentialsPath())) {
        setErrorMessage(tr("Could not remove the older encrypted credentials. "
                           "Sign out was not completed."));
        return;
    }
    if (!TokenStore(tokenDirectory()).remove(&removalError)) {
        setErrorMessage(removalError);
        return;
    }
    resetProfile(QString());
    QUrl revocationUrl;
    QByteArray revocationAuthorization;
    if (m_tokenLogin && isTrustedUrl(m_davUrl)) {
        revocationUrl = m_davUrl;
        QString path = revocationUrl.path();
        const QString suffix = QStringLiteral("remote.php/dav/");
        if (path.endsWith(suffix)) {
            path.chop(suffix.size());
            revocationUrl.setPath(path + QStringLiteral("ocs/v2.php/core/apppassword"));
            revocationAuthorization = m_authorizationHeader;
        }
    }
    cancelIndependentOpens();
    ++m_requestId;
    m_sharedScanBusy = false;
    if (m_delegatedBackgroundSync)
        finishBackgroundSharedScan(false, tr("Sync stopped because the account signed out."));
    m_localMonitor.reset();
    m_sharedChanges.clear();
    m_sharedPlan.clear();
    m_sharedDeferredPlan.clear();
    m_sharedAutoApply = false;
    m_sharedScanDirectories.clear();
    m_sharedScanEntries.clear();
    m_sharedScanDirtyCount = 0;
    m_sharedScanDirectoriesSinceCheckpoint = 0;
    m_sharedScanDirectoryCompleted = false;
    m_sharedScanVerified = false;
    m_sharedApplyPending = false;
    m_independentBranchQueue.clear();
    m_independentBranchesPrepared = false;
    m_placeholderOpening = false;
    m_placeholderSelected.clear();
    m_pendingOpenUri = QUrl();
    m_sharedRemoteDirectoryQueue.clear();
    m_sharedUploadQueue.clear();
    m_sharedUploadingConflictCopies = false;
    m_sharedDeleteQueue.clear();
    m_sharedRemoteDirectoryDeleteQueue.clear();
    m_sharedDownloadQueue.clear();
    m_sharedLocalDeleteQueue.clear();
    m_sharedLocalDirectoryDeleteQueue.clear();
    m_sharedApplyLock.reset();
    m_sharedReviewFingerprint.clear();
    m_openAfterReviewPath.clear();
    emit sharedScanChanged();
    m_reconnectTimer.stop();
    m_pinReconcileTimer.stop();
    m_openMaterializeTimer.stop();
    m_openMaterializeRequested = false;
    const QList<QNetworkReply *> replies = m_replies;
    m_replies.clear();
    for (QNetworkReply *reply : replies) {
        if (reply)
            reply->abort();
    }

    m_backgroundTask.stop(RuntimeManager::Task::StopFlag::Disable,
                          [](const RuntimeManager::Error &) {});
    if (!m_secureStoreRoot.isEmpty()) {
        QDBusInterface storage(kSstoreService, kSstoreObjectPath, kSstoreInterface,
                               QDBusConnection::systemBus());
        if (storage.isValid())
            storage.call(QStringLiteral("Close"));
        QSettings settings;
        settings.remove(QStringLiteral("secureStore/path"));
        settings.sync();
    }
    m_secureStoreRoot.clear();
    m_authorizationHeader.clear();
    m_secureStorePasswordHash.clear();
    m_pendingPassword.clear();
    m_pendingUsername.clear();
    m_tokenLogin = false;
    m_resuming = false;
    setRestoreOffline(false);
    setSessionNotice(QString());
    m_accountId.clear();
    m_storageQuota.clear();
    emit storageQuotaChanged();
    m_directoryCache.clear();
    m_cachedDirectories = QJsonObject();
    m_lastConnection = QDateTime();
    m_activeDownloads.clear();
    m_downloadProgress.clear();
    emit downloadProgressChanged();
    emit recentFilesChanged();
    emit connectionStatusChanged();
    emit pinsChanged();
    m_offlineLoginAllowed = false;
    m_secureStoreAlreadyOpened = false;
    m_secureStorePasswordVerified = false;
    m_connectionProbeInFlight = false;
    setPersistentFeaturesAvailable(false);
    setSecureStorageWarning(QString());
    setBusy(false);
    setSyncing(false);
    setAuthenticated(false);
    setServerConnected(false);
    QSettings legacySettings;
    const bool legacyExists = legacySettings.contains(QStringLiteral("secureStore/path"));
    setErrorMessage(legacyExists
        ? tr("An older encrypted vault may still contain credentials; it was not removed.")
        : QString());
    setSyncStatus(tr("Sign in to sync offline files."));
    if (!revocationAuthorization.isEmpty())
        revokeToken(revocationUrl, revocationAuthorization, m_requestId);
}

void NextcloudClient::revokeToken(const QUrl &url, const QByteArray &authorization,
                                  quint64 requestId)
{
    QNetworkRequest request(url);
    request.setRawHeader("Authorization", authorization);
    request.setRawHeader("OCS-APIRequest", "true");
    request.setAttribute(QNetworkRequest::FollowRedirectsAttribute, false);
    QNetworkReply *reply = m_network->deleteResource(request);
    m_replies.append(reply);
    QTimer::singleShot(30000, reply, [reply]() {
        if (reply->isRunning())
            reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, requestId]() {
        m_replies.removeAll(reply);
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QXmlStreamReader xml(reply->readAll());
        QString result;
        while (!xml.atEnd()) {
            xml.readNext();
            if (xml.isStartElement() && xml.name() == QStringLiteral("statuscode"))
                result = xml.readElementText();
        }
        const bool succeeded = reply->error() == QNetworkReply::NoError
            && status == 200 && !xml.hasError() && result == QStringLiteral("200");
        reply->deleteLater();
        if (requestId == m_requestId && !succeeded) {
            const QString failure = tr("The local token was removed, but server revocation "
                                       "failed. Revoke the app session in Nextcloud security "
                                       "settings.");
            setErrorMessage(m_errorMessage.isEmpty()
                            ? failure : m_errorMessage + QLatin1Char('\n') + failure);
        }
    });
}

void NextcloudClient::loadDirectory(const QString &path)
{
    loadDirectoryInternal(path, {});
}

void NextcloudClient::refreshDirectory(const QString &path, QObject *requester, int sequence)
{
    const QPointer<QObject> target(requester);
    loadDirectoryInternal(path, [this, target, sequence](bool success) {
        if (target)
            emit directoryRefreshFinished(target.data(), sequence, success);
    });
}

void NextcloudClient::loadDirectoryInternal(const QString &path,
                                            const std::function<void(bool)> &completion)
{
    if (!onlineReady()) {
        if (completion) {
            requireOnline();
            completion(false);
        }
        return;
    }

    const QUrl url = remoteUrl(path, true);
    if (!isTrustedUrl(url)) {
        setErrorMessage(tr("The requested folder is outside the configured Nextcloud account."));
        if (completion)
            completion(false);
        return;
    }

    sendRequest(url, "PROPFIND", kListingBody, "1",
                [this, path, completion](QNetworkReply *reply) {
        const int status = reply->attribute(
            QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QVariantList entries;
        QString failure;
        if ((status == 200 || status == 207)
            && reply->error() == QNetworkReply::NoError
            && parseFiles(reply->readAll(), path, &entries, &failure)) {
            const bool saved = saveDirectoryListing(path, entries);
            if (saved) {
                setErrorMessage(QString());
            } else {
                m_directoryCache.insert(path, entries);
                setErrorMessage(tr("The folder listing could not be saved to private app storage."));
            }
            emit filesChanged();
            emit directoryChanged(path);
            if (completion)
                completion(saved);
            return;
        }

        if (failure.isEmpty()) {
            if (status >= 300 && status < 400)
                failure = tr("Nextcloud redirected the request. Use its HTTPS address directly.");
            else if (status > 0)
                failure = tr("Could not load folder (HTTP %1).").arg(status);
            else
                failure = reply->errorString();
        }
        setErrorMessage(failure);
        if (m_directoryCache.contains(path)) {
            setSyncStatus(tr("Offline: showing the last saved folder listing."));
            emit directoryChanged(path);
        }
        if (completion)
            completion(false);
    }, false, completion ? 30000 : 0);
}

void NextcloudClient::togglePin(const QString &path, bool isDirectory)
{
    if (!m_authenticated)
        return;
    if (!requireOnline())
        return;
    const QStringList pathParts = path.split(QLatin1Char('/'));
    if (!m_authenticated || !m_persistentFeaturesAvailable
        || pathParts.contains(QStringLiteral(".."))
        || path.contains(QLatin1Char('\\')))
        return;

    QLockFile lock(QDir(m_cacheRoot).filePath(QStringLiteral("pins.lock")));
    if (!lock.tryLock(1000)) {
        setErrorMessage(tr("The offline list is busy. Please try again."));
        return;
    }
    QSettings settings;
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        setErrorMessage(tr("The offline list could not be read."));
        return;
    }
    QVariantMap pins = settings.value(accountSetting(QStringLiteral("offline/pins"))).toMap();
    if (!pins.contains(path) && isPinned(path)) {
        setErrorMessage(tr("This item is kept on device by a parent folder."));
        return;
    }
    if (pins.contains(path))
        pins.remove(path);
    else
        pins.insert(path, isDirectory);
    settings.setValue(accountSetting(QStringLiteral("offline/pins")), pins);
    const quint64 revision = settings.value(
        accountSetting(QStringLiteral("offline/pinRevision")), 0).toULongLong();
    settings.setValue(accountSetting(QStringLiteral("offline/pinRevision")), revision + 1);
    settings.setValue(accountSetting(QStringLiteral("offline/pinsDirty")), true);
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        setErrorMessage(tr("The offline list could not be saved."));
        return;
    }
    lock.unlock();
    setErrorMessage(QString());
    emit pinsChanged();
    emit filesChanged();
    emit offlineListSyncedChanged();
    setSyncStatus(tr("Offline list updated; changes are queued for sync."));
    if (!pins.isEmpty())
        configureBackgroundTask();
    queuePinReconciliation();
}

void NextcloudClient::deleteRemoteFile(const QString &path, bool isDirectory)
{
    if (!requireOnline())
        return;
    if (!safeRelativePath(path)) {
        setErrorMessage(tr("The file or folder path is invalid."));
        return;
    }

    sendMutationRequest(path, "DELETE", QUrl(),
                       [this, path]() {
        if (!removeLocalPathData(path)) {
            setErrorMessage(tr("The item was deleted from Nextcloud, but some local "
                               "offline data could not be updated."));
            return;
        }
        setErrorMessage(QString());
        const QString parent = parentPath(path);
        emit filesChanged();
        emit recentFilesChanged();
        emit pinsChanged();
        emit offlineListSyncedChanged();
        if (QSettings().value(accountSetting(QStringLiteral("offline/pinsDirty")),
                              false).toBool()) {
            setSyncStatus(tr("The offline list changed; updates are queued."));
            queuePinReconciliation();
        }
        loadDirectory(parent);
    }, isDirectory);
}

void NextcloudClient::renameRemoteFile(const QString &path, const QString &newName,
                                       bool isDirectory)
{
    if (!requireOnline())
        return;
    if (!safeRelativePath(path) || !safeRemoteName(newName)) {
        setErrorMessage(tr("The file or folder name is invalid."));
        return;
    }
    if (QFileInfo(path).fileName() == newName) {
        setErrorMessage(QString());
        return;
    }

    const QString newPath = parentPath(path).isEmpty()
        ? newName : parentPath(path) + QLatin1Char('/') + newName;
    const QUrl destination = remoteUrl(newPath, isDirectory);
    if (!isTrustedUrl(destination)) {
        setErrorMessage(tr("The rename destination is outside the configured account."));
        return;
    }

    sendMutationRequest(path, "MOVE", destination,
                        [this, path, newPath]() {
        if (!renameLocalPathData(path, newPath)) {
            setErrorMessage(tr("The item was renamed in Nextcloud, but local offline "
                               "data could not be fully updated."));
            return;
        }
        setErrorMessage(QString());
        const QString parent = parentPath(newPath);
        emit filesChanged();
        emit recentFilesChanged();
        emit pinsChanged();
        emit offlineListSyncedChanged();
        if (QSettings().value(accountSetting(QStringLiteral("offline/pinsDirty")),
                              false).toBool()) {
            setSyncStatus(tr("The offline list changed; updates are queued."));
            queuePinReconciliation();
        }
        loadDirectory(parent);
    }, isDirectory);
}

void NextcloudClient::sendMutationRequest(const QString &path,
                                         const QByteArray &method,
                                         const QUrl &destination,
                                         const std::function<void()> &onSuccess,
                                         bool isDirectory)
{
    if (!m_authenticated || !safeRelativePath(path)) {
        setErrorMessage(tr("Sign in and select a valid file or folder first."));
        return;
    }
    if (m_fileOperationInProgress) {
        setErrorMessage(tr("Another file operation is already in progress."));
        return;
    }

    m_mutationLock.reset(new QLockFile(QDir(m_cacheRoot).filePath(
        QStringLiteral("sync.lock"))));
    if (!m_mutationLock->tryLock()) {
        m_mutationLock.reset();
        setErrorMessage(tr("A sync is using the offline files. Try again when it finishes."));
        return;
    }

    QUrl url = remoteUrl(path, isDirectory);
    if (!isTrustedUrl(url) || (!destination.isEmpty() && !isTrustedUrl(destination))) {
        m_mutationLock.reset();
        setErrorMessage(tr("Refusing to modify a resource outside the configured HTTPS server."));
        return;
    }

    QNetworkRequest request(url);
    request.setRawHeader("Authorization", m_authorizationHeader);
    request.setAttribute(QNetworkRequest::FollowRedirectsAttribute, false);
    request.setHeader(QNetworkRequest::ContentTypeHeader,
                      QStringLiteral("application/xml; charset=utf-8"));
    if (method == "MOVE") {
        request.setRawHeader("Destination", destination.toEncoded());
        request.setRawHeader("Overwrite", "F");
    }

    setErrorMessage(QString());
    setFileOperationInProgress(true);
    QNetworkReply *reply = m_network->sendCustomRequest(request, method);
    m_replies.append(reply);
    const quint64 requestId = m_requestId;
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, path, method, onSuccess, requestId]() {
        m_replies.removeAll(reply);
        if (requestId == m_requestId) {
            const int status = reply->attribute(
                QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const bool succeeded = reply->error() == QNetworkReply::NoError
                && ((method == "DELETE"
                     && (status == 200 || status == 202 || status == 204))
                    || (method == "MOVE" && (status == 201 || status == 204)));
            setServerConnected(reply->error() == QNetworkReply::NoError
                               && status >= 200 && status < 300);
            if (succeeded) {
                onSuccess();
            } else if (status > 0) {
                setErrorMessage(tr("Nextcloud could not %1 the item (HTTP %2).")
                                .arg(method == "DELETE" ? tr("delete") : tr("rename"))
                                .arg(status));
            } else {
                setErrorMessage(reply->errorString());
            }
        }
        reply->deleteLater();
        m_mutationLock.reset();
        setFileOperationInProgress(false);
    });
}

bool NextcloudClient::removeLocalPathData(const QString &path)
{
    QLockFile pinsLock(QDir(m_cacheRoot).filePath(QStringLiteral("pins.lock")));
    if (!pinsLock.tryLock(1000)) {
        setErrorMessage(tr("The offline list is busy."));
        return false;
    }

    const QJsonObject oldDirectories = m_cachedDirectories;
    QVariantMap pins = pinMap();
    const QVariantMap oldPins = pins;
    for (const QString &key : m_cachedDirectories.keys()) {
        if (pathIsWithin(key, path)) {
            m_cachedDirectories.remove(key);
            m_directoryCache.remove(key);
            continue;
        }
        QJsonArray filtered;
        const QJsonArray entries = m_cachedDirectories.value(key).toArray();
        for (const QJsonValue &value : entries) {
            const QJsonObject entry = value.toObject();
            if (!pathIsWithin(entry.value(QStringLiteral("path")).toString(), path))
                filtered.append(value);
        }
        m_cachedDirectories.insert(key, filtered);
        m_directoryCache.insert(key, filtered.toVariantList());
    }
    for (auto it = pins.begin(); it != pins.end();) {
        if (pathIsWithin(it.key(), path))
            it = pins.erase(it);
        else
            ++it;
    }

    QSettings settings;
    const bool pinsChanged = pins != oldPins;
    bool saved = saveDirectoryCache();
    if (saved && pinsChanged) {
        settings.setValue(accountSetting(QStringLiteral("offline/pins")), pins);
        const quint64 revision = settings.value(
            accountSetting(QStringLiteral("offline/pinRevision")), 0).toULongLong();
        settings.setValue(accountSetting(QStringLiteral("offline/pinRevision")), revision + 1);
        settings.setValue(accountSetting(QStringLiteral("offline/pinsDirty")), true);
        settings.sync();
        saved = settings.status() == QSettings::NoError;
    }
    if (!saved) {
        m_cachedDirectories = oldDirectories;
        m_directoryCache = jsonObjectToVariantMap(oldDirectories);
        settings.setValue(accountSetting(QStringLiteral("offline/pins")), oldPins);
        settings.sync();
        saveDirectoryCache();
        setErrorMessage(tr("Local offline indexes could not be updated after deletion."));
        return false;
    }

    return true;
}

bool NextcloudClient::renameLocalPathData(const QString &path,
                                          const QString &newPath)
{
    QLockFile pinsLock(QDir(m_cacheRoot).filePath(QStringLiteral("pins.lock")));
    if (!pinsLock.tryLock(1000)) {
        setErrorMessage(tr("The offline list is busy."));
        return false;
    }

    const QJsonObject oldDirectories = m_cachedDirectories;
    QVariantMap pins = pinMap();
    const QVariantMap oldPins = pins;
    QJsonObject renamedDirectories;
    for (auto it = m_cachedDirectories.constBegin();
         it != m_cachedDirectories.constEnd(); ++it) {
        if (pathIsWithin(it.key(), path))
            continue;
        QJsonArray entries;
        for (const QJsonValue &value : it.value().toArray()) {
            QJsonObject entry = value.toObject();
            const QString entryPath = entry.value(QStringLiteral("path")).toString();
            if (pathIsWithin(entryPath, path)) {
                const QString updatedPath = newPath + entryPath.mid(path.size());
                entry.insert(QStringLiteral("path"), updatedPath);
                if (entryPath == path)
                    entry.insert(QStringLiteral("name"), QFileInfo(newPath).fileName());
            }
            entries.append(entry);
        }
        renamedDirectories.insert(it.key(), entries);
    }
    m_cachedDirectories = renamedDirectories;
    m_directoryCache = jsonObjectToVariantMap(renamedDirectories);
    QVariantMap renamedPins;
    for (auto it = pins.constBegin(); it != pins.constEnd(); ++it) {
        const QString key = pathIsWithin(it.key(), path)
            ? newPath + it.key().mid(path.size()) : it.key();
        renamedPins.insert(key, renamedPins.value(key).toBool() || it.value().toBool());
    }

    QSettings settings;
    const bool pinsChanged = renamedPins != oldPins;
    bool saved = saveDirectoryCache();
    if (saved && pinsChanged) {
        settings.setValue(accountSetting(QStringLiteral("offline/pins")), renamedPins);
        const quint64 revision = settings.value(
            accountSetting(QStringLiteral("offline/pinRevision")), 0).toULongLong();
        settings.setValue(accountSetting(QStringLiteral("offline/pinRevision")), revision + 1);
        settings.setValue(accountSetting(QStringLiteral("offline/pinsDirty")), true);
        settings.sync();
        saved = settings.status() == QSettings::NoError;
    }
    if (!saved) {
        m_cachedDirectories = oldDirectories;
        m_directoryCache = jsonObjectToVariantMap(oldDirectories);
        settings.setValue(accountSetting(QStringLiteral("offline/pins")), oldPins);
        settings.sync();
        saveDirectoryCache();
        setErrorMessage(tr("Local offline indexes could not be updated after rename."));
        return false;
    }
    return true;
}

void NextcloudClient::setFileOperationInProgress(bool value)
{
    if (m_fileOperationInProgress == value)
        return;
    m_fileOperationInProgress = value;
    emit fileOperationInProgressChanged();
}

void NextcloudClient::queuePinReconciliation()
{
    if (!m_isBackgroundSync && !m_syncing)
        m_pinReconcileTimer.start(0);
}

bool NextcloudClient::openTrackedIndependentCopy(const QString &path, bool *found)
{
    *found = false;
    const QString recordsPath = QDir(m_cacheRoot).filePath(QStringLiteral("independent-copies"));
    const QFileInfo recordsInfo(recordsPath);
    if (recordsInfo.isSymLink() || (recordsInfo.exists() && !recordsInfo.isDir())) {
        setErrorMessage(tr("The opened file synchronization state is invalid."));
        return false;
    }
    const QDir records(recordsPath);
    QStringList copies;
    bool materialize = false;
    for (const QString &name : records.entryList(QStringList() << QStringLiteral("*.json"),
                                                QDir::Files | QDir::Hidden, QDir::Name)) {
        const QString recordPath = records.filePath(name);
        QFile record(recordPath);
        if (QFileInfo(recordPath).isSymLink() || !record.open(QIODevice::ReadOnly)) {
            setErrorMessage(tr("Could not read the opened file synchronization state."));
            return false;
        }
        const QJsonDocument document = QJsonDocument::fromJson(record.readAll());
        const QJsonObject data = document.object();
        const QString recordedPath = data.value(QStringLiteral("path")).toString();
        const QString folder = data.value(QStringLiteral("folder")).toString();
        const QString hash = data.value(QStringLiteral("hash")).toString();
        if (!document.isObject() || !safeRelativePath(recordedPath)
            || !folder.startsWith(QStringLiteral(".AuroOo-open-"))
            || folder.contains(QLatin1Char('/')) || folder.contains(QLatin1Char('\\'))
            || name != folder + QStringLiteral(".json")
            || !QRegularExpression(QStringLiteral("^[0-9a-f]{64}$")).match(hash).hasMatch()) {
            setErrorMessage(tr("The opened file synchronization state is invalid."));
            return false;
        }
        if (recordedPath != path)
            continue;
        const QString directory = QDir(QFileInfo(m_sharedRoot).absolutePath()).filePath(folder);
        copies.append(QDir(directory).filePath(QFileInfo(path).fileName()));
        materialize = materialize || data.value(QStringLiteral("materialize")).toBool(true);
    }
    if (copies.isEmpty())
        return true;
    *found = true;
    if (copies.size() != 1) {
        setErrorMessage(tr("Several previously opened copies need review: %1").arg(copies.join(QStringLiteral(", "))));
        return false;
    }
    const QFileInfo copy(copies.first());
    const QByteArray directory = QFile::encodeName(copy.absolutePath());
    const int parent = ::open(directory.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    const int fd = parent < 0 ? -1 : ::openat(parent, QFile::encodeName(copy.fileName()).constData(),
                                                O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    struct stat info;
    const bool safe = fd >= 0 && ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode);
    if (fd >= 0)
        ::close(fd);
    if (parent >= 0)
        ::close(parent);
    if (!safe) {
        setErrorMessage(tr("The previously opened copy is missing or unsafe: %1").arg(copy.filePath()));
        return false;
    }
    if (!openLocalFile(copy.filePath()))
        return false;
    if (materialize) {
        m_openMaterializeRequested = true;
        m_openMaterializeTimer.start(0);
    }
    return true;
}

void NextcloudClient::openFile(const QString &path, const QString &name)
{
    Q_UNUSED(name)
    if (!m_authenticated)
        return;
    if (!safeRelativePath(path)) {
        setErrorMessage(tr("The file or folder path is invalid."));
        return;
    }
    bool found = false;
    if (!openTrackedIndependentCopy(path, &found) || found)
        return;
    if (m_sharedScanBusy || m_sharedApplyPending || m_syncing
        || m_fileOperationInProgress || m_backgroundSyncing || m_isBackgroundSync
        || m_activeDownloads.contains(path)) {
        if (!openAvailableSharedFile(path, &found, false) || found)
            return;
        if (requireOnline())
            openDuringSync(path);
        return;
    }
    if (m_activeOpenDownloads.contains(path)) {
        setErrorMessage(tr("This file is already being downloaded."));
        return;
    }
    if (!openAvailableSharedFile(path, &found) || found)
        return;
    if (!requireOnline())
        return;
    m_openAfterReviewPath = path;
    previewSharedSync();
    if (!m_sharedScanBusy)
        m_openAfterReviewPath.clear();
}

void NextcloudClient::cancelIndependentOpens()
{
    ++m_openRequestId;
    const QList<QNetworkReply *> replies = m_openReplies;
    m_openReplies.clear();
    m_activeOpenDownloads.clear();
    m_openDownloadProgress.clear();
    for (QNetworkReply *reply : replies) {
        if (reply)
            reply->abort();
    }
    if (!replies.isEmpty())
        emit downloadProgressChanged();
}

void NextcloudClient::openDuringSync(const QString &path)
{
    bool found = false;
    if (!openTrackedIndependentCopy(path, &found) || found)
        return;
    const QString lockName = QStringLiteral("open-")
        + QString::fromLatin1(QCryptographicHash::hash(path.toUtf8(), QCryptographicHash::Sha256).toHex())
        + QStringLiteral(".lock");
    const QSharedPointer<QLockFile> openLock(new QLockFile(QDir(m_cacheRoot).filePath(lockName)));
    openLock->setStaleLockTime(0);
    if (!openLock->tryLock()) {
        setErrorMessage(openLock->error() == QLockFile::LockFailedError
            ? tr("This file is already being opened.")
            : tr("The file opening lock could not be checked."));
        return;
    }
    if (!openTrackedIndependentCopy(path, &found) || found)
        return;
    const QFileInfo parent(QFileInfo(m_sharedRoot).absolutePath());
    if (m_sharedRoot.isEmpty() || !parent.isDir() || parent.isSymLink()) {
        setErrorMessage(tr("The shared user folder is unavailable."));
        return;
    }
    const QSharedPointer<QTemporaryDir> temporary(new QTemporaryDir(
        QDir(parent.absoluteFilePath()).filePath(QStringLiteral(".AuroOo-open-XXXXXX"))));
    if (!temporary->isValid()) {
        setErrorMessage(tr("Could not create temporary storage."));
        return;
    }
    const QString name = QFileInfo(path).fileName();
    const QString target = QDir(temporary->path()).filePath(name);
    downloadFile(path, name, target, QByteArray(),
                 [this, temporary, openLock, target, path](bool success, const QString &failure,
                                           bool, const QByteArray &etag, bool) {
        if (!success) {
            setErrorMessage(failure);
            return;
        }
        const quint64 openRequestId = m_openRequestId;
        const QString directory = temporary->path();
        const QString name = QFileInfo(path).fileName();
        auto *watcher = new QFutureWatcher<IndependentCopyPreparation>(this);
        connect(watcher, &QFutureWatcher<IndependentCopyPreparation>::finished, this,
                [this, watcher, temporary, openLock, target, path, directory, etag, openRequestId]() {
            const IndependentCopyPreparation result = watcher->result();
            watcher->deleteLater();
            if (openRequestId != m_openRequestId)
                return;
            QString error;
            if (!result.success || !saveIndependentCopy(path, directory, etag, result.hash, &error)) {
                setErrorMessage(tr("Could not track the opened file for synchronization."));
                return;
            }
            temporary->setAutoRemove(false);
            openLocalFile(target);
            m_openMaterializeRequested = true;
            m_openMaterializeTimer.start(0);
        });
        watcher->setFuture(QtConcurrent::run(&m_openPreparationPool, [directory, name]() {
            IndependentCopyPreparation result;
            result.success = SharedSnapshot::hashVerifiedFile(directory, name, &result.hash,
                                                               &result.failure);
            return result;
        }));
    }, QByteArray(), -1, true);
}

bool NextcloudClient::saveIndependentCopy(const QString &path, const QString &directory,
                                          const QByteArray &etag, const QByteArray &hash,
                                          QString *error)
{
    const QString folder = QFileInfo(directory).fileName();
    const QString records = QDir(m_cacheRoot).filePath(QStringLiteral("independent-copies"));
    if (!QDir().mkpath(records)) {
        *error = tr("Could not track the opened file for synchronization.");
        return false;
    }
    QSaveFile record(QDir(records).filePath(folder + QStringLiteral(".json")));
    const QJsonObject data{{QStringLiteral("path"), path},
                           {QStringLiteral("folder"), folder},
                           {QStringLiteral("etag"), QString::fromLatin1(etag)},
                           {QStringLiteral("hash"), QString::fromLatin1(hash)},
                           {QStringLiteral("materialize"), true}};
    const QByteArray bytes = QJsonDocument(data).toJson(QJsonDocument::Compact);
    if (!record.open(QIODevice::WriteOnly) || record.write(bytes) != bytes.size()
        || !record.commit()) {
        *error = tr("Could not track the opened file for synchronization.");
        return false;
    }
    return true;
}

bool NextcloudClient::finishIndependentCopyMaterialization(const QString &path, QString *error,
                                                           const QByteArray &restoredEtag,
                                                           const QByteArray &restoredHash)
{
    const QStringList records = m_independentCopyMaterializations.value(path);
    for (const QString &recordPath : records) {
        QFile source(recordPath);
        if (!source.open(QIODevice::ReadOnly)) {
            *error = tr("Could not save the opened file synchronization state.");
            return false;
        }
        const QJsonDocument document = QJsonDocument::fromJson(source.readAll());
        source.close();
        QJsonObject data = document.object();
        if (!document.isObject() || data.value(QStringLiteral("path")).toString() != path) {
            *error = tr("The opened file synchronization state is invalid.");
            return false;
        }
        data.insert(QStringLiteral("materialize"), false);
        if (!restoredEtag.isEmpty()) {
            data.insert(QStringLiteral("etag"), QString::fromLatin1(restoredEtag));
            data.insert(QStringLiteral("hash"), QString::fromLatin1(restoredHash));
            data.remove(QStringLiteral("remotePath"));
        }
        const QByteArray bytes = QJsonDocument(data).toJson(QJsonDocument::Compact);
        QSaveFile record(recordPath);
        if (!record.open(QIODevice::WriteOnly) || record.write(bytes) != bytes.size()
            || !record.commit()) {
            *error = tr("Could not save the opened file synchronization state.");
            return false;
        }
    }
    m_independentCopyMaterializations.remove(path);
    return true;
}

void NextcloudClient::startIndependentCopySync()
{
    m_independentCopyRecords.clear();
    const QString cacheRoot = m_cacheRoot;
    const QString sharedRoot = m_sharedRoot;
    const quint64 requestId = m_requestId;
    const quint64 generation = m_sharedScanGeneration;
    auto *watcher = new QFutureWatcher<IndependentCopyScanResult>(this);
    connect(watcher, &QFutureWatcher<IndependentCopyScanResult>::finished, this,
            [this, watcher, requestId, generation]() {
        const IndependentCopyScanResult result = watcher->result();
        watcher->deleteLater();
        if (requestId != m_requestId || generation != m_sharedScanGeneration || !m_sharedScanBusy)
            return;
        if (!result.failure.isEmpty()) {
            finishSharedScan(result.failure);
            return;
        }
        m_independentCopyRecords = result.records;
        m_independentCopyConflicts = result.conflicts;
        m_independentCopyLocations = result.locations;
        m_independentCopyMaterializations = result.materializations;
        m_independentCopyMaterializationLocations = result.materializationLocations;
        syncNextIndependentCopy();
    });
    watcher->setFuture(QtConcurrent::run([cacheRoot, sharedRoot]() {
        IndependentCopyScanResult result;
        const QDir records(QDir(cacheRoot).filePath(QStringLiteral("independent-copies")));
        QHash<QString, int> changedCopies;
        for (const QString &name : records.entryList(QStringList() << QStringLiteral("*.json"),
                                                    QDir::Files | QDir::Hidden, QDir::Name)) {
            const QString recordPath = records.filePath(name);
            QFile record(recordPath);
            if (!record.open(QIODevice::ReadOnly)) {
                result.failure = tr("Could not read the opened file synchronization state.");
                return result;
            }
            const QJsonDocument document = QJsonDocument::fromJson(record.readAll());
            const QJsonObject data = document.object();
            const QString path = data.value(QStringLiteral("path")).toString();
            const QString folder = data.value(QStringLiteral("folder")).toString();
            const QByteArray oldHash = data.value(QStringLiteral("hash")).toString().toLatin1();
            if (!document.isObject() || !safeRelativePath(path)
                || !folder.startsWith(QStringLiteral(".AuroOo-open-"))
                || folder.contains(QLatin1Char('/')) || folder.contains(QLatin1Char('\\'))
                || name != folder + QStringLiteral(".json")
                || !QRegularExpression(QStringLiteral("^[0-9a-f]{64}$"))
                        .match(QString::fromLatin1(oldHash)).hasMatch()) {
                result.failure = tr("The opened file synchronization state is invalid.");
                return result;
            }
            const QString directory = QDir(QFileInfo(sharedRoot).absolutePath()).filePath(folder);
            const QFileInfo directoryInfo(directory);
            const QString copyPath = QDir(directory).filePath(QFileInfo(path).fileName());
            const QFileInfo copyInfo(copyPath);
            if (directoryInfo.isSymLink() || copyInfo.isSymLink()) {
                result.failure = tr("Could not inspect an opened file: %1")
                                     .arg(tr("Symbolic links are not supported."));
                return result;
            }
            if (directoryInfo.exists() && copyInfo.exists()) {
                QByteArray hash;
                QString failure;
                if (!SharedSnapshot::hashVerifiedFile(directory, QFileInfo(path).fileName(),
                                                      &hash, &failure)) {
                    result.failure = tr("Could not inspect an opened file: %1").arg(failure);
                    return result;
                }
                if (hash != oldHash) {
                    result.locations[path].append(copyPath);
                    if (++changedCopies[path] > 1)
                        result.conflicts.insert(path);
                    if (data.contains(QStringLiteral("remotePath")))
                        result.conflicts.insert(path);
                }
                if (data.value(QStringLiteral("materialize")).toBool(true)) {
                    result.materializations[path].append(recordPath);
                    result.materializationLocations[path].append(copyPath);
                }
            }
            if (data.contains(QStringLiteral("branchPending")))
                result.conflicts.insert(path);
            result.records.enqueue(recordPath);
        }
        return result;
    }));
}

void NextcloudClient::scheduleNextIndependentCopy()
{
    const quint64 requestId = m_requestId;
    const quint64 generation = m_sharedScanGeneration;
    QTimer::singleShot(0, this, [this, requestId, generation]() {
        if (requestId == m_requestId && generation == m_sharedScanGeneration && m_sharedScanBusy)
            syncNextIndependentCopy();
    });
}

bool NextcloudClient::independentPathTypeConflict(const QString &path) const
{
    if (m_sharedRemoteDirectories.contains(path) || m_sharedLocalDirectories.contains(path))
        return true;
    QString parent = path;
    while (parent.contains(QLatin1Char('/'))) {
        parent = parent.left(parent.lastIndexOf(QLatin1Char('/')));
        if (m_sharedRemoteFiles.contains(parent) || m_sharedLocalFiles.contains(parent))
            return true;
    }
    const QFileInfo current(QDir(m_sharedRoot).filePath(path));
    return current.isDir() || current.isSymLink();
}

bool NextcloudClient::prepareIndependentBranches(QString *error)
{
    m_independentBranchQueue.clear();
    QSet<QString> paths;
    for (const SyncPlanner::Change &change : m_sharedPlan) {
        if (change.action == SyncPlanner::Conflict
            && m_independentCopyConflicts.contains(change.path))
            paths.insert(change.path);
    }
    if (paths.isEmpty())
        return true;
    for (const QString &path : paths) {
        if (independentPathTypeConflict(path)) {
            *error = tr("An opened file has a file/folder type conflict. Review the path again.");
            return false;
        }
    }
    const QDir records(QDir(m_cacheRoot).filePath(QStringLiteral("independent-copies")));
    for (const QString &name : records.entryList(QStringList() << QStringLiteral("*.json"),
                                                QDir::Files | QDir::Hidden, QDir::Name)) {
        const QString recordPath = records.filePath(name);
        QFile record(recordPath);
        if (QFileInfo(recordPath).isSymLink() || !record.open(QIODevice::ReadOnly)) {
            *error = tr("Could not read the opened file synchronization state.");
            return false;
        }
        QJsonObject data = QJsonDocument::fromJson(record.readAll()).object();
        record.close();
        const QString path = data.value(QStringLiteral("path")).toString();
        if (!paths.contains(path))
            continue;
        if (data.value(QStringLiteral("materialize")).toBool(true)
            && !m_independentCopyMaterializations[path].contains(recordPath))
            m_independentCopyMaterializations[path].append(recordPath);
        const QString folder = data.value(QStringLiteral("folder")).toString();
        const QString directory = QDir(QFileInfo(m_sharedRoot).absolutePath()).filePath(folder);
        if (!safeRelativePath(path) || !folder.startsWith(QStringLiteral(".AuroOo-open-"))
            || folder.contains(QLatin1Char('/')) || folder.contains(QLatin1Char('\\'))
            || name != folder + QStringLiteral(".json") || QFileInfo(directory).isSymLink()) {
            *error = tr("The opened file synchronization state is invalid.");
            return false;
        }
        if (!data.contains(QStringLiteral("branchPending"))) {
            QByteArray hash;
            if (!SharedSnapshot::hashVerifiedFile(directory, QFileInfo(path).fileName(), &hash, error))
                return false;
            if (hash == data.value(QStringLiteral("hash")).toString().toLatin1()) {
                continue;
            }
            QString recovery;
            if (!prepareSharedRecovery(&recovery, error))
                return false;
            const QString snapshotName = QUuid::createUuid().toString().mid(1, 36);
            QFile snapshot(QDir(recovery).filePath(snapshotName));
            const int snapshotFd = ::open(QFile::encodeName(snapshot.fileName()).constData(),
                                         O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (snapshotFd < 0) {
                *error = tr("Could not create an opened file snapshot.");
                return false;
            }
            if (!snapshot.open(snapshotFd, QIODevice::WriteOnly, QFileDevice::AutoCloseHandle)
                || !SharedSnapshot::copyVerifiedFile(directory, QFileInfo(path).fileName(),
                                                     hash, &snapshot, error)
                || !snapshot.flush() || ::fsync(snapshot.handle()) != 0) {
                *error = tr("Could not persist an opened file snapshot.");
                return false;
            }
            snapshot.close();
            const int fd = ::open(QFile::encodeName(recovery).constData(),
                                  O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            const bool durable = fd >= 0 && ::fsync(fd) == 0;
            if (fd >= 0)
                ::close(fd);
            if (!durable) {
                *error = tr("Could not persist an opened file snapshot directory.");
                return false;
            }
            const QString suffix = QFileInfo(path).suffix();
            data.insert(QStringLiteral("branchPending"), QJsonObject{
                {QStringLiteral("snapshot"), snapshotName},
                {QStringLiteral("hash"), QString::fromLatin1(hash)},
                {QStringLiteral("target"), path + QStringLiteral(".conflict-") + snapshotName
                    + (suffix.isEmpty() ? QString() : QStringLiteral(".") + suffix)}});
            if (!saveIndependentRecord(recordPath, data, error))
                return false;
        }
        m_independentBranchQueue.enqueue(recordPath);
    }
    if (!m_independentBranchQueue.isEmpty()) {
        m_sharedBase.remoteIndexValid = false;
        m_sharedBase.remoteRootEtag.clear();
        m_sharedBase.remoteScanPending = false;
        m_sharedBase.scanFiles.clear();
        m_sharedBase.scanDirectories.clear();
        m_sharedBase.scanPendingDirectories.clear();
        m_sharedBase.scanVisitedDirectories.clear();
        m_sharedRemoteRootEtag.clear();
        if (!SharedState::save(QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                               m_accountId, m_sharedBase, error))
            return false;
    }
    return true;
}

bool NextcloudClient::restoreMissingIndependentCopy(const QString &path, QString *error)
{
    const QStringList records = m_independentCopyMaterializations.value(path);
    if (records.isEmpty()) {
        *error = tr("Could not read the opened file synchronization state.");
        return false;
    }
    QString directory;
    QByteArray hash;
    const QString name = QFileInfo(path).fileName();
    for (const QString &recordPath : records) {
        QFile record(recordPath);
        if (QFileInfo(recordPath).isSymLink() || !record.open(QIODevice::ReadOnly)) {
            *error = tr("Could not read the opened file synchronization state.");
            return false;
        }
        const QJsonDocument document = QJsonDocument::fromJson(record.readAll());
        const QJsonObject data = document.object();
        const QString folder = data.value(QStringLiteral("folder")).toString();
        if (!document.isObject() || data.value(QStringLiteral("path")).toString() != path
            || !folder.startsWith(QStringLiteral(".AuroOo-open-"))
            || folder.contains(QLatin1Char('/')) || folder.contains(QLatin1Char('\\'))
            || QFileInfo(recordPath).fileName() != folder + QStringLiteral(".json")) {
            *error = tr("The opened file synchronization state is invalid.");
            return false;
        }
        const QString candidate = QDir(QFileInfo(m_sharedRoot).absolutePath()).filePath(folder);
        QByteArray candidateHash;
        if (!SharedSnapshot::hashVerifiedFile(candidate, name, &candidateHash, error))
            return false;
        if (!hash.isEmpty() && hash != candidateHash) {
            *error = tr("Several previously opened copies need review: %1")
                         .arg(m_independentCopyMaterializationLocations.value(path).join(QStringLiteral(", ")));
            return false;
        }
        hash = candidateHash;
        if (directory.isEmpty())
            directory = candidate;
    }
    QTemporaryFile snapshot(QDir(m_cacheRoot).filePath(QStringLiteral("restore-opened-XXXXXX")));
    if (!snapshot.open()
        || !SharedSnapshot::copyVerifiedFile(directory, name, hash, &snapshot, error)
        || !snapshot.flush() || ::fsync(snapshot.handle()) != 0) {
        if (error->isEmpty())
            *error = tr("Could not prepare an opened file for synchronization.");
        return false;
    }
    const auto existing = m_sharedLocalFiles.constFind(path);
    if (existing != m_sharedLocalFiles.cend()
        && (existing->kind != SyncPlanner::File || existing->hash != hash
            || !SharedSnapshot::copyVerifiedFile(m_sharedRoot, path, hash, nullptr, error))) {
        if (error->isEmpty())
            *error = tr("Local files changed after review. Review the changes again.");
        return false;
    }
    if (existing == m_sharedLocalFiles.cend()
        && !SharedSnapshot::isFileAbsent(m_sharedRoot, path, error))
        return false;

    SharedState::State revised = m_sharedBase;
    revised.files.remove(path);
    revised.remoteIndexValid = false;
    revised.remoteRootEtag.clear();
    if (!SharedState::save(QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                           m_accountId, revised, error))
        return false;
    m_sharedBase = revised;
    if (existing == m_sharedLocalFiles.cend()
        && !SharedSnapshot::linkVerifiedFile(m_cacheRoot, QFileInfo(snapshot.fileName()).fileName(),
                                             m_sharedRoot, path, hash, error))
        return false;
    SyncPlanner::Local local;
    local.kind = SyncPlanner::File;
    local.hash = hash;
    m_sharedLocalFiles.insert(path, local);
    return true;
}

void NextcloudClient::applyNextIndependentBranch()
{
    if (!m_sharedApplyPending)
        return;
    if (m_independentBranchQueue.isEmpty()) {
        QString error;
        for (const QString &path : m_independentCopyConflicts) {
            if (m_independentCopyMaterializations.contains(path)
                && !m_sharedRemoteFiles.contains(path)
                && !restoreMissingIndependentCopy(path, &error)) {
                finishSharedApply(false, error);
                return;
            }
        }
        const QVector<SyncPlanner::Change> underlying = SyncPlanner::compare(
            m_sharedBase.files, m_sharedRemoteFiles, m_sharedLocalFiles);
        QVector<SyncPlanner::Change> plan;
        for (const SyncPlanner::Change &change : m_sharedPlan) {
            if (change.action != SyncPlanner::Conflict
                || !m_independentCopyConflicts.contains(change.path)) {
                plan.append(change);
                continue;
            }
            if (independentPathTypeConflict(change.path)) {
                finishSharedApply(false, tr("An opened file has a file/folder type conflict. "
                                           "No conflicting path was replaced."));
                return;
            }
            const auto base = m_sharedBase.files.constFind(change.path);
            const auto remote = m_sharedRemoteFiles.constFind(change.path);
            QString error;
            if (base != m_sharedBase.files.cend() && base->materialized
                && remote != m_sharedRemoteFiles.cend() && base->etag == remote->etag
                && SyncPlanner::hasStrongEtag(remote->etag)
                && SharedSnapshot::copyVerifiedFile(m_sharedRoot, change.path, base->hash,
                                                     nullptr, &error)) {
                if (!finishIndependentCopyMaterialization(change.path, &error)) {
                    finishSharedApply(false, error);
                    return;
                }
            }
            bool found = false;
            for (const SyncPlanner::Change &original : underlying) {
                if (original.path != change.path)
                    continue;
                SyncPlanner::Change resolved = original;
                if (m_independentCopyMaterializations.contains(change.path)) {
                    if (resolved.action == SyncPlanner::CreatePlaceholder
                        || resolved.action == SyncPlanner::RestoreRemoteAfterConflict
                        || resolved.action == SyncPlanner::DeleteRemote)
                        resolved.action = SyncPlanner::CreatePinnedPlaceholder;
                    else if (resolved.action == SyncPlanner::UpdatePlaceholder)
                        resolved.action = SyncPlanner::Download;
                    else if (resolved.action == SyncPlanner::DeleteLocal
                             || resolved.action == SyncPlanner::RemoveMissingRecord) {
                        finishSharedApply(false, tr("The opened file has not been safely published "
                            "in the shared folder. Its publication request was retained."));
                        return;
                    }
                }
                plan.append(resolved);
                found = true;
            }
            if (!found && m_independentCopyMaterializations.contains(change.path)
                && base != m_sharedBase.files.cend() && !base->materialized
                && remote != m_sharedRemoteFiles.cend()
                && SyncPlanner::hasStrongEtag(remote->etag)) {
                plan.append(SyncPlanner::Change{change.path, SyncPlanner::Download,
                                               remote->etag, base->hash});
            } else if (!found && m_independentCopyMaterializations.contains(change.path)) {
                finishSharedApply(false, tr("The opened file has not been safely published "
                                           "in the shared folder. Its publication request was retained."));
                return;
            }
        }
        m_sharedPlan = plan;
        applyReviewedSharedSync();
        return;
    }
    const QString recordPath = m_independentBranchQueue.head();
    QFile record(recordPath);
    if (!record.open(QIODevice::ReadOnly)) {
        finishSharedApply(false, tr("Could not read the independent copy journal."));
        return;
    }
    const QJsonObject data = QJsonDocument::fromJson(record.readAll()).object();
    const QJsonObject pending = data.value(QStringLiteral("branchPending")).toObject();
    const QString target = pending.value(QStringLiteral("target")).toString();
    const QString snapshotName = pending.value(QStringLiteral("snapshot")).toString();
    const QByteArray hash = pending.value(QStringLiteral("hash")).toString().toLatin1();
    if (!safeRelativePath(target) || snapshotName.isEmpty()
        || snapshotName.contains(QLatin1Char('/')) || snapshotName.contains(QLatin1Char('\\'))
        || hash.size() != 64 || !isTrustedUrl(remoteUrl(target, false))) {
        finishSharedApply(false, tr("The independent copy journal is invalid."));
        return;
    }
    const QString recovery = QDir(m_cacheRoot).filePath(QStringLiteral("shared-recovery"));
    const QSharedPointer<QTemporaryFile> upload(new QTemporaryFile(
        QDir(m_cacheRoot).filePath(QStringLiteral("branch-upload-XXXXXX"))));
    QString error;
    if (!upload->open() || !SharedSnapshot::copyVerifiedFile(
            recovery, snapshotName, hash, upload.data(), &error)
        || !upload->flush() || !upload->seek(0)) {
        finishSharedApply(false, tr("Could not verify the independent copy snapshot: %1").arg(error));
        return;
    }
    // The journal and immutable snapshot precede every request. A retry never overwrites.
    QNetworkRequest request(remoteUrl(target, false));
    request.setRawHeader("Authorization", m_authorizationHeader);
    request.setRawHeader("If-None-Match", "*");
    request.setAttribute(QNetworkRequest::FollowRedirectsAttribute, false);
    QNetworkReply *reply = m_network->put(request, upload.data());
    m_replies.append(reply);
    const quint64 requestId = m_requestId;
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, upload, requestId, recordPath, data]() {
        m_replies.removeAll(reply);
        reply->deleteLater();
        if (requestId != m_requestId || !m_sharedApplyPending)
            return;
        verifyIndependentBranch(recordPath, data);
    });
}

void NextcloudClient::verifyIndependentBranch(const QString &recordPath, const QJsonObject &data)
{
    const QJsonObject pending = data.value(QStringLiteral("branchPending")).toObject();
    const QString target = pending.value(QStringLiteral("target")).toString();
    const QByteArray expected = pending.value(QStringLiteral("hash")).toString().toLatin1();
    const QSharedPointer<QTemporaryDir> verification(new QTemporaryDir(
        QDir(m_cacheRoot).filePath(QStringLiteral("branch-check-XXXXXX"))));
    if (!verification->isValid()) {
        finishSharedApply(false, tr("Could not verify the uploaded branch; its journal was retained."));
        return;
    }
    const QString downloaded = QDir(verification->path()).filePath(QStringLiteral("content"));
    downloadFile(target, QFileInfo(target).fileName(), downloaded, QByteArray(),
                 [this, verification, downloaded, recordPath, data, target, expected]
                 (bool success, const QString &error, bool, const QByteArray &etag, bool) {
        if (!m_sharedApplyPending)
            return;
        if (!success || !SyncPlanner::hasStrongEtag(etag)
            || fileHash(downloaded).toLatin1() != expected) {
            finishSharedApply(false, tr("The independent branch could not be verified. "
                "No file was overwritten; the snapshot and journal were retained for retry. %1").arg(error));
            return;
        }
        QJsonObject updated = data;
        updated.insert(QStringLiteral("remotePath"), target);
        updated.insert(QStringLiteral("etag"), QString::fromLatin1(etag));
        updated.insert(QStringLiteral("hash"), QString::fromLatin1(expected));
        updated.remove(QStringLiteral("branchPending"));
        QString failure;
        if (!saveIndependentRecord(recordPath, updated, &failure)) {
            finishSharedApply(false, failure);
            return;
        }
        m_independentBranchQueue.dequeue();
        QTimer::singleShot(0, this, &NextcloudClient::applyNextIndependentBranch);
    });
}

void NextcloudClient::syncNextIndependentCopy()
{
    if (!m_sharedScanBusy)
        return;
    if (m_independentCopyRecords.isEmpty()) {
        finishSharedScan();
        return;
    }
    const QString recordPath = m_independentCopyRecords.dequeue();
    QFile record(recordPath);
    if (!record.open(QIODevice::ReadOnly)) {
        finishSharedScan(tr("Could not read the opened file synchronization state."));
        return;
    }
    const QJsonDocument document = QJsonDocument::fromJson(record.readAll());
    const QJsonObject data = document.object();
    const QString path = data.value(QStringLiteral("path")).toString();
    const QString folder = data.value(QStringLiteral("folder")).toString();
    const QByteArray etag = data.value(QStringLiteral("etag")).toString().toLatin1();
    const QByteArray oldHash = data.value(QStringLiteral("hash")).toString().toLatin1();
    if (!document.isObject() || !safeRelativePath(path)
        || !folder.startsWith(QStringLiteral(".AuroOo-open-"))
        || folder.contains(QLatin1Char('/')) || folder.contains(QLatin1Char('\\'))
        || QFileInfo(recordPath).fileName() != folder + QStringLiteral(".json")
        || !QRegularExpression(QStringLiteral("^[0-9a-f]{64}$")).match(QString::fromLatin1(oldHash)).hasMatch()) {
        finishSharedScan(tr("The opened file synchronization state is invalid."));
        return;
    }
    if (m_independentCopyConflicts.contains(path)) {
        scheduleNextIndependentCopy();
        return;
    }
    const QString directory = QDir(QFileInfo(m_sharedRoot).absolutePath()).filePath(folder);
    const QString name = QFileInfo(path).fileName();
    const QSharedPointer<QTemporaryFile> snapshot(
        new QTemporaryFile(QDir(m_cacheRoot).filePath(QStringLiteral("opened-upload-XXXXXX"))));
    if (!snapshot->open()) {
        finishSharedScan(tr("Could not prepare an opened file for synchronization."));
        return;
    }
    const int snapshotFd = ::dup(snapshot->handle());
    if (snapshotFd < 0) {
        finishSharedScan(tr("Could not prepare an opened file for synchronization."));
        return;
    }
    const quint64 requestId = m_requestId;
    const quint64 generation = m_sharedScanGeneration;
    auto *watcher = new QFutureWatcher<IndependentCopyPreparation>(this);
    connect(watcher, &QFutureWatcher<IndependentCopyPreparation>::finished, this,
            [this, watcher, snapshot, requestId, generation, recordPath, data, path, etag,
             directory, name, oldHash]() {
        const IndependentCopyPreparation result = watcher->result();
        watcher->deleteLater();
        if (requestId != m_requestId || generation != m_sharedScanGeneration || !m_sharedScanBusy)
            return;
        if (!result.success) {
            finishSharedScan(result.failure);
            return;
        }
        if (result.missing) {
            scheduleNextIndependentCopy();
            return;
        }
        if (result.hash.isEmpty()) {
            const QString remotePath = data.value(QStringLiteral("remotePath")).toString(path);
            if (!safeRelativePath(remotePath)) {
                finishSharedScan(tr("The opened file synchronization state is invalid."));
                return;
            }
            const auto remote = m_sharedRemoteFiles.constFind(remotePath);
            if (remote != m_sharedRemoteFiles.cend() && remote->etag != etag) {
                if (!SyncPlanner::hasStrongEtag(remote->etag)) {
                    finishSharedScan(tr("The file versions cannot be verified safely."));
                    return;
                }
                refreshIndependentCopy(recordPath, data, path, directory, name,
                                       oldHash, remotePath, remote->etag);
            } else {
                scheduleNextIndependentCopy();
            }
            return;
        }
        const QByteArray copyHash = result.hash;
        const QString copyPath = QDir(directory).filePath(name);
        if (!m_independentCopyLocations[path].contains(copyPath))
            m_independentCopyLocations[path].append(copyPath);
        const auto remote = m_sharedRemoteFiles.constFind(path);
        const auto base = m_sharedBase.files.constFind(path);
        const auto local = m_sharedLocalFiles.constFind(path);
        if (!SyncPlanner::hasStrongEtag(etag)
            || remote == m_sharedRemoteFiles.cend() || remote->etag != etag
            || (base == m_sharedBase.files.cend() && local != m_sharedLocalFiles.cend())
            || (base != m_sharedBase.files.cend() && local == m_sharedLocalFiles.cend())
            || (base != m_sharedBase.files.cend() && local != m_sharedLocalFiles.cend()
                && base->hash != local->hash)) {
            m_independentCopyConflicts.insert(path);
            scheduleNextIndependentCopy();
            return;
        }
        if (!snapshot->seek(0)) {
            finishSharedScan(tr("Could not prepare an opened file for synchronization."));
            return;
        }
        const QUrl url = remoteUrl(path, false);
        if (!isTrustedUrl(url)) {
            finishSharedScan(tr("Refusing to send credentials outside the configured HTTPS server."));
            return;
        }
        m_sharedBase.remoteIndexValid = false;
        m_sharedBase.remoteRootEtag.clear();
        m_sharedBase.remoteScanPending = false;
        m_sharedBase.scanFiles.clear();
        m_sharedBase.scanDirectories.clear();
        m_sharedBase.scanPendingDirectories.clear();
        m_sharedBase.scanVisitedDirectories.clear();
        QString stateError;
        if (!SharedState::save(QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                               m_accountId, m_sharedBase, &stateError)) {
            finishSharedScan(tr("Could not save the server sync index: %1").arg(stateError));
            return;
        }
        QNetworkRequest request(url);
        request.setRawHeader("Authorization", m_authorizationHeader);
        request.setRawHeader("If-Match", etag);
        request.setAttribute(QNetworkRequest::FollowRedirectsAttribute, false);
        QNetworkReply *reply = m_network->put(request, snapshot.data());
        m_replies.append(reply);
        connect(reply, &QNetworkReply::finished, this,
                [this, reply, snapshot, requestId, generation, recordPath, data, path, copyHash]() {
            m_replies.removeAll(reply);
            if (requestId != m_requestId || generation != m_sharedScanGeneration || !m_sharedScanBusy) {
                reply->deleteLater();
                return;
            }
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const QByteArray newEtag = reply->rawHeader("ETag");
            const bool ok = reply->error() == QNetworkReply::NoError
                && (status == 200 || status == 201 || status == 204);
            reply->deleteLater();
            if (!ok || !SyncPlanner::hasStrongEtag(newEtag)) {
                finishSharedScan(tr("Could not safely synchronize an opened file (HTTP %1).").arg(status));
                return;
            }
            QJsonObject updated = data;
            updated.insert(QStringLiteral("etag"), QString::fromLatin1(newEtag));
            updated.insert(QStringLiteral("hash"), QString::fromLatin1(copyHash));
            const QByteArray bytes = QJsonDocument(updated).toJson(QJsonDocument::Compact);
            QSaveFile record(recordPath);
            if (!record.open(QIODevice::WriteOnly) || record.write(bytes) != bytes.size()
                || !record.commit()) {
                finishSharedScan(tr("The opened file was uploaded, but its synchronization state could not be saved."));
                return;
            }
            m_sharedRemoteFiles[path].etag = newEtag;
            m_independentCopyUploadedPaths.insert(path);
            m_sharedRemoteRootEtag.clear();
            scheduleNextIndependentCopy();
        });
        });
    watcher->setFuture(QtConcurrent::run([directory, name, oldHash, snapshotFd]() {
        IndependentCopyPreparation result;
        QFile output;
        if (!output.open(snapshotFd, QIODevice::WriteOnly, QFileDevice::AutoCloseHandle)) {
            ::close(snapshotFd);
            result.failure = tr("Could not prepare an opened file for synchronization.");
            return result;
        }
        const QFileInfo directoryInfo(directory);
        const QFileInfo copyInfo(QDir(directory).filePath(name));
        if (directoryInfo.isSymLink() || copyInfo.isSymLink()) {
            result.failure = tr("Could not inspect an opened file: %1")
                                 .arg(tr("Symbolic links are not supported."));
            return result;
        }
        if (!directoryInfo.exists() || !copyInfo.exists()) {
            result.success = true;
            result.missing = true;
            return result;
        }
        QString failure;
        if (!SharedSnapshot::hashVerifiedFile(directory, name, &result.hash, &failure)) {
            result.failure = tr("Could not inspect an opened file: %1").arg(failure);
            return result;
        }
        if (result.hash == oldHash) {
            result.hash.clear();
            result.success = true;
            return result;
        }
        if (!SharedSnapshot::copyVerifiedFile(directory, name, result.hash, &output, &failure)
            || !output.flush()) {
            result.failure = tr("Could not prepare an opened file for synchronization.");
            return result;
        }
        result.success = true;
        return result;
    }));
}

void NextcloudClient::refreshIndependentCopy(const QString &recordPath, const QJsonObject &data,
                                             const QString &path, const QString &directory,
                                             const QString &name, const QByteArray &oldHash,
                                             const QString &remotePath, const QByteArray &remoteEtag)
{
    const QSharedPointer<QTemporaryDir> temporary(new QTemporaryDir(
        QDir(m_cacheRoot).filePath(QStringLiteral("opened-refresh-XXXXXX"))));
    if (!temporary->isValid()) {
        finishSharedScan(tr("Could not prepare an opened file for synchronization."));
        return;
    }
    const QString staged = QDir(temporary->path()).filePath(QStringLiteral("content"));
    const quint64 generation = m_sharedScanGeneration;
    downloadFile(remotePath, name, staged, QByteArray(),
                 [this, temporary, staged, recordPath, data, path, directory, name,
                  oldHash, remoteEtag, generation](bool success, const QString &error, bool,
                                       const QByteArray &etag, bool) {
        if (!m_sharedScanBusy || generation != m_sharedScanGeneration)
            return;
        if (!success || etag != remoteEtag) {
            finishSharedScan(success ? tr("The server file changed during download.") : error);
            return;
        }
        const QByteArray newHash = fileHash(staged).toLatin1();
        if (newHash.isEmpty()) {
            finishSharedScan(tr("Could not safely persist the downloaded file."));
            return;
        }
        QString failure;
        const SharedSnapshot::ReplaceResult result = SharedSnapshot::replaceUnchangedFile(
            temporary->path(), QStringLiteral("content"), directory, name, oldHash, newHash, &failure);
        if (result == SharedSnapshot::ReplaceResult::Changed) {
            m_independentCopyConflicts.insert(path);
            const QString location = QDir(directory).filePath(name);
            if (!m_independentCopyLocations[path].contains(location))
                m_independentCopyLocations[path].append(location);
            scheduleNextIndependentCopy();
            return;
        }
        if (result != SharedSnapshot::ReplaceResult::Replaced) {
            finishSharedScan(failure);
            return;
        }
        QJsonObject updated = data;
        updated.insert(QStringLiteral("etag"), QString::fromLatin1(etag));
        updated.insert(QStringLiteral("hash"), QString::fromLatin1(newHash));
        if (!saveIndependentRecord(recordPath, updated, &failure)) {
            finishSharedScan(failure);
            return;
        }
        scheduleNextIndependentCopy();
    }, remoteEtag);
}

bool NextcloudClient::openAvailableSharedFile(const QString &path, bool *found,
                                              bool openPlaceholder)
{
    *found = false;
    SharedState::State state;
    QString error;
    const SharedState::LoadResult loaded = SharedState::load(
        QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
        m_accountId, &state, &error);
    if (loaded == SharedState::Invalid) {
        setErrorMessage(tr("Could not read the shared sync state: %1").arg(error));
        return false;
    }
    if (!state.files.contains(path))
        return true;
    QMap<QString, SyncPlanner::Local> files;
    QSet<QString> directories;
    if (!SharedSnapshot::scan(m_sharedRoot, m_accountId, &files, &directories, &error)) {
        setErrorMessage(tr("Could not inspect the shared sync folder: %1").arg(error));
        return false;
    }
    const SyncPlanner::Local local = files.value(path);
    if (local.kind == SyncPlanner::File) {
        if (!SharedSnapshot::copyVerifiedFile(m_sharedRoot, path, local.hash, nullptr, &error)) {
            setErrorMessage(error);
            return false;
        }
        *found = true;
        return openLocalFile(QDir(m_sharedRoot).filePath(path));
    }
    if (local.kind == SyncPlanner::Placeholder) {
        if (!openPlaceholder)
            return true;
        if (!requireOnline())
            return false;
        *found = true;
        requestOpenUri(QUrl::fromLocalFile(
            QDir(m_sharedRoot).filePath(path + QStringLiteral(".aurooo"))));
    }
    return true;
}

bool NextcloudClient::copyToDownloads(const QString &source, const QString &name,
                                      const QString &directory, QString *result)
{
    if (directory.isEmpty() || !QFileInfo(directory).isDir()) {
        *result = tr("The Downloads folder is unavailable.");
        return false;
    }
    QFile input(source);
    if (!input.open(QIODevice::ReadOnly)) {
        *result = tr("Could not read the file to save it to Downloads.");
        return false;
    }
    const QFileInfo nameInfo(name);
    const QString suffix = nameInfo.suffix();
    const QString base = suffix.isEmpty() ? name : name.left(name.size() - suffix.size() - 1);
    for (int i = 0; i < 10000; ++i) {
        const QString candidate = i == 0 ? name
            : base + QStringLiteral(" (%1)").arg(i)
              + (suffix.isEmpty() ? QString() : QLatin1Char('.') + suffix);
        const QString destination = QDir(directory).filePath(candidate);
        const int fd = ::open(QFile::encodeName(destination).constData(),
                              O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd < 0) {
            if (errno == EEXIST)
                continue;
            *result = tr("Could not save the file to Downloads.");
            return false;
        }
        QFile output;
        if (!output.open(fd, QIODevice::WriteOnly, QFileDevice::AutoCloseHandle)) {
            ::close(fd);
            QFile::remove(destination);
            *result = tr("Could not save the file to Downloads.");
            return false;
        }
        bool ok = true;
        while (!input.atEnd()) {
            const QByteArray chunk = input.read(65536);
            if (chunk.isEmpty() || output.write(chunk) != chunk.size()) {
                ok = false;
                break;
            }
        }
        ok = ok && input.error() == QFile::NoError && output.flush();
        output.close();
        if (!ok) {
            if (!QFile::remove(destination))
                *result = tr("Could not save the file or remove the incomplete copy in Downloads.");
            else
                *result = tr("Could not save the file to Downloads.");
            return false;
        }
        *result = destination;
        return true;
    }
    *result = tr("Could not find an available filename in Downloads.");
    return false;
}

void NextcloudClient::downloadToDevice(const QString &path)
{
    if (!m_authenticated || !safeRelativePath(path)) {
        setErrorMessage(tr("Sign in and select a valid file first."));
        return;
    }
    const QString name = QFileInfo(path).fileName();
    const QString downloads = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    const auto saveCopy = [this, name, downloads](const QString &source) {
        QString result;
        if (!copyToDownloads(source, name, downloads, &result)) {
            setErrorMessage(result);
        } else {
            setErrorMessage(QString());
            setSyncStatus(tr("Saved a copy to Downloads: %1").arg(QFileInfo(result).fileName()));
        }
    };
    if (!QDir().mkpath(m_cacheRoot)) {
        setErrorMessage(tr("Could not create temporary storage."));
        return;
    }
    QSharedPointer<QTemporaryFile> temporary(new QTemporaryFile(
        QDir(m_cacheRoot).filePath(QStringLiteral("export-XXXXXX"))));
    if (!temporary->open()) {
        setErrorMessage(tr("Could not create a temporary download."));
        return;
    }
    const QString target = temporary->fileName();
    SharedState::State state;
    QString error;
    const SharedState::LoadResult loaded = SharedState::load(
        QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
        m_accountId, &state, &error);
    if (loaded == SharedState::Invalid) {
        setErrorMessage(tr("Could not read the shared sync state: %1").arg(error));
        return;
    }
    if (state.files.contains(path)) {
        QMap<QString, SyncPlanner::Local> files;
        QSet<QString> directories;
        if (!SharedSnapshot::scan(m_sharedRoot, m_accountId, &files, &directories, &error)) {
            setErrorMessage(tr("Could not inspect the shared sync folder: %1").arg(error));
            return;
        }
        const SyncPlanner::Local local = files.value(path);
        if (local.kind == SyncPlanner::File) {
            if (!SharedSnapshot::copyVerifiedFile(m_sharedRoot, path, local.hash,
                                                  temporary.data(), &error)
                || !temporary->flush()) {
                setErrorMessage(error.isEmpty() ? tr("Could not create a temporary copy.") : error);
                return;
            }
            temporary->close();
            saveCopy(target);
            return;
        }
    }
    temporary->close();
    if (!requireOnline())
        return;
    downloadFile(path, name, target, QByteArray(),
                 [this, temporary, target, saveCopy](bool success, const QString &failure,
                                                     bool, const QByteArray &, bool) {
        if (!success) {
            setErrorMessage(failure);
            return;
        }
        saveCopy(target);
    });
}

void NextcloudClient::uploadFile(const QString &directory, const QUrl &fileUrl)
{
    if (!requireOnline())
        return;
    const QString localPath = fileUrl.toLocalFile();
    const QFileInfo info(localPath);
    const QString name = info.fileName();
    if (!m_authenticated || (!directory.isEmpty() && !safeRelativePath(directory))
        || !fileUrl.isLocalFile() || !info.isFile() || !safeRemoteName(name)) {
        setErrorMessage(tr("Select a valid local file and destination folder."));
        return;
    }
    if (m_fileOperationInProgress) {
        setErrorMessage(tr("Another file operation is already in progress."));
        return;
    }
    const QString path = directory.isEmpty() ? name : directory + QLatin1Char('/') + name;
    for (const QVariant &entry : m_directoryCache.value(directory).toList()) {
        if (entry.toMap().value(QStringLiteral("path")).toString() == path) {
            setErrorMessage(tr("A file with that name already exists in this folder."));
            return;
        }
    }
    const QUrl url = remoteUrl(path, false);
    if (!isTrustedUrl(url)) {
        setErrorMessage(tr("Refusing to upload outside the configured HTTPS server."));
        return;
    }
    QFile *input = new QFile(localPath);
    if (!input->open(QIODevice::ReadOnly)) {
        delete input;
        setErrorMessage(tr("The selected file could not be opened for reading."));
        return;
    }
    if (!QDir().mkpath(m_cacheRoot)) {
        delete input;
        setErrorMessage(tr("Could not create private account storage."));
        return;
    }
    m_mutationLock.reset(new QLockFile(QDir(m_cacheRoot).filePath(QStringLiteral("sync.lock"))));
    if (!m_mutationLock->tryLock()) {
        m_mutationLock.reset();
        delete input;
        setErrorMessage(tr("A sync is using the offline files. Try again when it finishes."));
        return;
    }
    QNetworkRequest request(url);
    request.setRawHeader("Authorization", m_authorizationHeader);
    request.setRawHeader("If-None-Match", "*");
    request.setAttribute(QNetworkRequest::FollowRedirectsAttribute, false);
    request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/octet-stream"));
    request.setHeader(QNetworkRequest::ContentLengthHeader, info.size());
    setErrorMessage(QString());
    setFileOperationInProgress(true);
    m_uploadItem = QVariantMap{{QStringLiteral("path"), path},
                               {QStringLiteral("name"), name},
                               {QStringLiteral("size"), info.size()},
                               {QStringLiteral("isDirectory"), false},
                               {QStringLiteral("isPinned"), false},
                               {QStringLiteral("isExplicitlyPinned"), false},
                               {QStringLiteral("isUploading"), true}};
    m_uploadProgress.insert(path, -1.0);
    emit uploadProgressChanged();
    emit filesChanged();
    QNetworkReply *reply = m_network->put(request, input);
    input->setParent(reply);
    m_replies.append(reply);
    const quint64 requestId = m_requestId;
    connect(reply, &QNetworkReply::uploadProgress, this,
            [this, path, requestId](qint64 sent, qint64 total) {
        if (requestId != m_requestId)
            return;
        m_uploadProgress.insert(path, total > 0
                                ? qBound(0.0, double(sent) / total, 1.0) : -1.0);
        emit uploadProgressChanged();
    });
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, input, path, directory, requestId]() {
        m_replies.removeAll(reply);
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const bool succeeded = input->error() == QFile::NoError
            && reply->error() == QNetworkReply::NoError
            && (status == 200 || status == 201 || status == 204);
        if (requestId == m_requestId) {
            m_uploadItem.clear();
            m_uploadProgress.remove(path);
            emit uploadProgressChanged();
            emit filesChanged();
            if (succeeded) {
                loadDirectory(directory);
                if (isPinned(path))
                    queuePinReconciliation();
            } else if (status == 412) {
                setErrorMessage(tr("A file with that name already exists in this folder."));
            } else if (input->error() != QFile::NoError) {
                setErrorMessage(tr("Could not read the selected file during upload."));
            } else if (status > 0) {
                setErrorMessage(tr("Could not upload the file (HTTP %1).").arg(status));
            } else {
                setErrorMessage(reply->errorString());
            }
            m_mutationLock.reset();
            setFileOperationInProgress(false);
        }
        reply->deleteLater();
    });
}

bool NextcloudClient::openLocalFile(const QString &path)
{
    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(path))) {
        setErrorMessage(tr("No installed application could open this file."));
        return false;
    }
    setErrorMessage(QString());
    return true;
}

bool NextcloudClient::sharedScanBusy() const
{
    return m_sharedScanBusy || m_sharedApplyPending;
}

QVariantList NextcloudClient::sharedSyncChanges() const
{
    return m_sharedChanges;
}

QString NextcloudClient::sharedLastSync() const
{
    if (m_accountId.isEmpty())
        return QString();
    return QSettings().value(accountSetting(QStringLiteral("shared/lastApplied"))).toString();
}

void NextcloudClient::previewSharedSync()
{
    if (m_sharedApplyPending) {
        setErrorMessage(tr("Another file operation is already in progress."));
        return;
    }
    beginSharedScan();
}

void NextcloudClient::requestOpenUri(const QUrl &uri)
{
    if (!uri.isValid() || !uri.isLocalFile() || uri.hasQuery() || uri.hasFragment()
        || !uri.host().isEmpty() || !QDir::isAbsolutePath(uri.toLocalFile())
        || !uri.toLocalFile().endsWith(QStringLiteral(".aurooo"))) {
        setErrorMessage(tr("Only AuroOo placeholders in the shared folder can be opened."));
        return;
    }
    if (!m_pendingOpenUri.isEmpty() || m_placeholderOpening) {
        setErrorMessage(tr("Another placeholder is already being opened."));
        return;
    }
    m_pendingOpenUri = uri;
    if (onlineReady()) {
        startPendingPlaceholder();
        return;
    }
    if (m_authenticated) {
        QString path;
        QByteArray hash;
        QString failure;
        if (SharedSnapshot::resolvePlaceholder(m_sharedRoot, m_accountId, uri.toLocalFile(),
                                               &path, &hash, &failure)) {
            bool found = false;
            if (!openTrackedIndependentCopy(path, &found) || found) {
                m_pendingOpenUri.clear();
                return;
            }
        }
    }
    setSessionNotice(tr("Sign in and connect to open the selected placeholder."));
}

void NextcloudClient::startPendingPlaceholder()
{
    if (m_pendingOpenUri.isEmpty() || !onlineReady())
        return;
    const QUrl uri = m_pendingOpenUri;
    m_pendingOpenUri = QUrl();
    QString path;
    QByteArray hash;
    QString failure;
    if (!SharedSnapshot::resolvePlaceholder(m_sharedRoot, m_accountId, uri.toLocalFile(),
                                             &path, &hash, &failure)) {
        setErrorMessage(tr("Could not open the placeholder: %1").arg(failure));
        return;
    }
    bool found = false;
    if (!openTrackedIndependentCopy(path, &found) || found)
        return;
    if (m_sharedScanBusy || m_sharedApplyPending || m_syncing
        || m_fileOperationInProgress || m_backgroundSyncing || m_accountId.isEmpty()) {
        setErrorMessage(tr("Another file operation is already in progress."));
        return;
    }
    m_sharedApplyLock.reset(new QLockFile(QDir(m_cacheRoot).filePath(QStringLiteral("sync.lock"))));
    if (!m_sharedApplyLock->tryLock()) {
        const QLockFile::LockError lockError = m_sharedApplyLock->error();
        m_sharedApplyLock.reset();
        if (lockError == QLockFile::LockFailedError)
            openDuringSync(path);
        else
            setErrorMessage(tr("The file operation lock could not be checked."));
        return;
    }
    m_placeholderSelected = path;
    m_placeholderOpening = true;
    beginSharedScan();
    if (!m_sharedScanBusy && m_placeholderOpening) {
        m_placeholderOpening = false;
        m_placeholderSelected.clear();
        m_sharedApplyLock.reset();
    }
}

void NextcloudClient::beginSharedScan()
{
    if (!requireOnline())
        return;
    if (!m_persistentFeaturesAvailable || m_accountId.isEmpty()) {
        setErrorMessage(tr("Sign in with persistent storage enabled to review shared files."));
        return;
    }
    if (m_sharedScanBusy || m_syncing || m_fileOperationInProgress || m_backgroundSyncing) {
        setErrorMessage(tr("Another file operation is already in progress."));
        return;
    }
    if (m_sharedRoot.isEmpty()) {
        setErrorMessage(tr("The shared user folder is unavailable."));
        return;
    }
    QScopedPointer<QLockFile> scanLock;
    if (!m_sharedApplyLock) {
        scanLock.reset(new QLockFile(QDir(m_cacheRoot).filePath(QStringLiteral("sync.lock"))));
        if (!scanLock->tryLock()) {
            if (!m_openAfterReviewPath.isEmpty()
                && scanLock->error() == QLockFile::LockFailedError) {
                const QString path = m_openAfterReviewPath;
                m_openAfterReviewPath.clear();
                openDuringSync(path);
            } else {
                setErrorMessage(tr("Another file operation is already in progress."));
            }
            return;
        }
    }
    m_sharedChanges.clear();
    m_sharedPlan.clear();
    m_sharedDeferredPlan.clear();
    m_sharedAutoApply = false;
    m_sharedRemoteFiles.clear();
    m_sharedRemoteDirectories.clear();
    m_sharedRemoteRootEtag.clear();
    m_sharedLocalFiles.clear();
    m_sharedLocalDirectories.clear();
    m_sharedScanDirectories.clear();
    m_sharedScanEntries.clear();
    m_sharedScanDirtyCount = 0;
    m_sharedScanDirectoriesSinceCheckpoint = 0;
    m_sharedScanDirectoryCompleted = false;
    m_sharedScanVerified = false;
    m_sharedVisitedDirectories.clear();
    m_sharedBase = SharedState::State();
    QString failure;
    const SharedState::LoadResult loaded = SharedState::load(
        QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
        m_accountId, &m_sharedBase, &failure);
    if (loaded == SharedState::Invalid) {
        setErrorMessage(tr("Could not read the shared sync state: %1").arg(failure));
        emit sharedScanChanged();
        return;
    }
    const QFileInfo root(m_sharedRoot);
    if (root.isSymLink()) {
        setErrorMessage(tr("The shared sync folder must not be a symbolic link."));
        emit sharedScanChanged();
        return;
    }
    const QString recoveryMarker = QDir(m_cacheRoot).filePath(
        QStringLiteral("shared-directory-recovery"));
    bool restoringDirectories = QFileInfo::exists(recoveryMarker);
    if ((!root.exists() && loaded == SharedState::Loaded) || restoringDirectories) {
        if (loaded != SharedState::Loaded || !m_sharedBase.files.isEmpty()
            || QFileInfo::exists(QDir(m_cacheRoot).filePath(QStringLiteral("shared-removal.json")))) {
            setErrorMessage(tr("The shared sync folder is missing. Restore it before syncing."));
            emit sharedScanChanged();
            return;
        }
        if (!restoringDirectories) {
            QSaveFile marker(recoveryMarker);
            if (!marker.open(QIODevice::WriteOnly) || marker.write("1") != 1 || !marker.commit()) {
                setErrorMessage(tr("Could not save the shared folder recovery state."));
                emit sharedScanChanged();
                return;
            }
            restoringDirectories = true;
        }
    }
    if (restoringDirectories) {
        const int directory = ::open(QFile::encodeName(m_cacheRoot).constData(),
                                     O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        const int marker = directory < 0 ? -1
            : ::openat(directory, "shared-directory-recovery", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        struct stat markerStat;
        const bool durable = marker >= 0 && ::fstat(marker, &markerStat) == 0
            && S_ISREG(markerStat.st_mode) && ::fsync(marker) == 0 && ::fsync(directory) == 0;
        if (marker >= 0)
            ::close(marker);
        if (directory >= 0)
            ::close(directory);
        if (!durable) {
            setErrorMessage(tr("Could not save the shared folder recovery state."));
            emit sharedScanChanged();
            return;
        }
    }
    if (!recoverSharedRemoval(&failure)) {
        setErrorMessage(tr("Could not recover the shared sync: %1").arg(failure));
        emit sharedScanChanged();
        return;
    }
    if (!root.exists()
        && !SharedSnapshot::createDirectory(root.absolutePath(), root.fileName(), &failure)) {
        setErrorMessage(tr("Could not create the shared sync folder: %1").arg(failure));
        emit sharedScanChanged();
        return;
    }
    if (restoringDirectories) {
        QStringList directories = m_sharedBase.directories.values();
        directories.sort();
        for (const QString &directory : directories) {
            const QFileInfo entry(QDir(m_sharedRoot).filePath(directory));
            const bool ok = entry.exists()
                ? SharedSnapshot::containsDirectory(m_sharedRoot, directory, &failure)
                : SharedSnapshot::createDirectory(m_sharedRoot, directory, &failure);
            if (!ok) {
                setErrorMessage(tr("Could not restore the shared sync folders: %1").arg(failure));
                emit sharedScanChanged();
                return;
            }
        }
        m_sharedBase.remoteIndexValid = false;
        m_sharedBase.remoteRootEtag.clear();
        m_sharedBase.remoteFiles.clear();
        m_sharedBase.remoteDirectories.clear();
        m_sharedBase.remoteScanPending = false;
        m_sharedBase.scanRootEtag.clear();
        m_sharedBase.scanFiles.clear();
        m_sharedBase.scanDirectories.clear();
        m_sharedBase.scanPendingDirectories.clear();
        m_sharedBase.scanVisitedDirectories.clear();
        if (!SharedState::save(QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                               m_accountId, m_sharedBase, &failure)
            || !QFile::remove(recoveryMarker)) {
            setErrorMessage(tr("Could not finish restoring the shared sync folders."));
            emit sharedScanChanged();
            return;
        }
    }
    if (scanLock)
        m_sharedApplyLock.reset(scanLock.take());
    m_sharedScanBusy = true;
    m_independentCopiesProcessed = false;
    m_independentCopyConflicts.clear();
    m_independentCopyLocations.clear();
    m_independentCopyMaterializations.clear();
    m_independentCopyMaterializationLocations.clear();
    m_independentCopyUploadedPaths.clear();
    setErrorMessage(QString());
    emit sharedScanChanged();
    const QString sharedRoot = m_sharedRoot;
    const QString account = m_accountId;
    const quint64 requestId = m_requestId;
    const quint64 scanGeneration = ++m_sharedScanGeneration;
    std::shared_ptr<SharedLocalMonitor> monitor = m_localMonitor;
    QSet<QString> changed;
    const bool sameMonitor = monitor && monitor->root == sharedRoot && monitor->account == account;
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const bool fullScanDue = sameMonitor && (!monitor->lastFullScan.isValid()
        || monitor->lastFullScan.elapsed() >= m_localFullScanIntervalMs
        || nowMs < monitor->lastFullScanWallMs
        || nowMs - monitor->lastFullScanWallMs >= m_localFullScanIntervalMs);
    bool incremental = sameMonitor && !fullScanDue
        && readLocalChanges(monitor->fd, monitor->watches, &monitor->fileWatches, &changed);
    m_localMonitor.reset();
    if (!incremental) {
        if (sameMonitor && !fullScanDue)
            qWarning("Local change events are incomplete; scanning the local tree again.");
        monitor = std::make_shared<SharedLocalMonitor>();
        monitor->fd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (monitor->fd < 0)
            qWarning("Local change monitoring is unavailable; scanning the local tree.");
        monitor->root = sharedRoot;
        monitor->account = account;
    }
    QFutureWatcher<SharedLocalScanResult> *watcher = new QFutureWatcher<SharedLocalScanResult>(this);
    connect(watcher, &QFutureWatcher<SharedLocalScanResult>::finished, this,
            [this, watcher, requestId, scanGeneration, monitor, incremental]() {
        const SharedLocalScanResult result = watcher->result();
        watcher->deleteLater();
        if (requestId != m_requestId || scanGeneration != m_sharedScanGeneration
            || !m_sharedScanBusy)
            return;
        if (!result.success) {
            m_localMonitor.reset();
            finishSharedScan(tr("Could not inspect the shared sync folder: %1").arg(result.failure));
            return;
        }
        if (result.watching) {
            QSet<QString> duringScan;
            QMap<int, QSet<QString>> fileWatches = result.fileWatches;
            if (!readLocalChanges(monitor->fd, result.watches, &fileWatches, &duringScan)
                || !duringScan.isEmpty()) {
                m_localMonitor.reset();
                finishSharedScan(tr("The local files changed during the scan. Try again."));
                return;
            }
            monitor->watches = result.watches;
            monitor->fileWatches = fileWatches;
            monitor->files = result.files;
            monitor->directories = result.directories;
            if (!incremental) {
                monitor->lastFullScan.start();
                monitor->lastFullScanWallMs = QDateTime::currentMSecsSinceEpoch();
            }
            m_localMonitor = monitor;
        } else {
            if (monitor->fd >= 0)
                qWarning("Some local folders could not be monitored; the next sync will rescan them.");
            m_localMonitor.reset();
        }
        m_sharedLocalFiles = result.files;
        m_sharedLocalDirectories = result.directories;
        m_sharedScanDirectories.enqueue(QString());
        scanNextSharedDirectory();
    });
    watcher->setFuture(QtConcurrent::run([sharedRoot, account, monitor, changed, incremental]() {
        SharedLocalScanResult result;
        result.watching = monitor->fd >= 0;
        if (incremental) {
            result.files = monitor->files;
            result.directories = monitor->directories;
            result.watches = monitor->watches;
            result.fileWatches = monitor->fileWatches;
            result.success = SharedSnapshot::scanChanged(sharedRoot, account, monitor->fd,
                &result.watches, &result.watching, changed, &result.files,
                &result.directories, &result.failure, &result.fileWatches);
        } else if (result.watching) {
            result.success = SharedSnapshot::scanWatched(sharedRoot, account, monitor->fd,
                &result.watches, &result.watching, &result.files,
                &result.directories, &result.failure, &result.fileWatches);
        } else {
            result.success = SharedSnapshot::scan(sharedRoot, account, &result.files,
                                                  &result.directories, &result.failure);
        }
        return result;
    }));
}

void NextcloudClient::restoreSharedRemoteSubtree(const QString &directory)
{
    const QString prefix = directory.isEmpty() ? QString() : directory + QLatin1Char('/');
    for (auto it = m_sharedBase.remoteDirectories.cbegin();
         it != m_sharedBase.remoteDirectories.cend(); ++it) {
        if (it.key().startsWith(prefix) && it.key() != directory) {
            m_sharedRemoteDirectories.insert(it.key(), it.value());
            m_sharedVisitedDirectories.insert(it.key());
            m_sharedScanEntries.enqueue(QVariantMap{
                {QStringLiteral("path"), it.key()},
                {QStringLiteral("isDirectory"), true}});
        }
    }
    for (auto it = m_sharedBase.remoteFiles.cbegin();
         it != m_sharedBase.remoteFiles.cend(); ++it) {
        if (it.key().startsWith(prefix)) {
            m_sharedRemoteFiles.insert(it.key(), it.value());
            m_sharedScanEntries.enqueue(QVariantMap{
                {QStringLiteral("path"), it.key()},
                {QStringLiteral("isDirectory"), false},
                {QStringLiteral("etag"), QString::fromUtf8(it.value().etag)}});
        }
    }
}

void NextcloudClient::scheduleSharedScan(bool processEntries)
{
    const quint64 generation = m_sharedScanGeneration;
    QTimer::singleShot(0, this, [this, generation, processEntries]() {
        if (!m_sharedScanBusy || generation != m_sharedScanGeneration)
            return;
        if (processEntries)
            processSharedScanEntries();
        else
            scanNextSharedDirectory();
    });
}

void NextcloudClient::scanNextSharedDirectory()
{
    if (!m_sharedScanBusy)
        return;
    if (m_sharedScanDirectories.isEmpty()) {
        if (!m_sharedScanVerified && m_sharedVisitedDirectories.size() > 1
            && SyncPlanner::hasStrongEtag(m_sharedRemoteRootEtag)) {
            m_sharedScanVerified = true;
            const quint64 generation = m_sharedScanGeneration;
            sendRequest(remoteUrl(QString(), true), "PROPFIND", kListingBody, "0",
                        [this, generation](QNetworkReply *reply) {
                if (!m_sharedScanBusy || generation != m_sharedScanGeneration)
                    return;
                const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                if ((status != 200 && status != 207) || reply->error() != QNetworkReply::NoError) {
                    finishSharedScan(status > 0
                        ? tr("Could not verify the server tree (HTTP %1).").arg(status)
                        : reply->errorString());
                    return;
                }
                QVariantList entries;
                QByteArray rootEtag;
                QString failure;
                if (!parseFiles(reply->readAll(), QString(), &entries, &failure, true, &rootEtag)) {
                    finishSharedScan(failure);
                    return;
                }
                if (rootEtag != m_sharedRemoteRootEtag) {
                    finishSharedScan(tr("The server changed during synchronization. Try again."));
                    return;
                }
                finishSharedScan();
            });
        } else {
            finishSharedScan();
        }
        return;
    }
    const QString directory = m_sharedScanDirectories.dequeue();
    if (m_sharedVisitedDirectories.contains(directory)) {
        finishSharedScan(tr("Nextcloud returned a duplicate folder."));
        return;
    }
    m_sharedVisitedDirectories.insert(directory);
    const quint64 generation = m_sharedScanGeneration;
    sendRequest(remoteUrl(directory, true), "PROPFIND", kListingBody, "1",
                [this, directory, generation](QNetworkReply *reply) {
        if (!m_sharedScanBusy || generation != m_sharedScanGeneration)
            return;
        const int status = reply->attribute(
            QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if ((status != 200 && status != 207)
            || reply->error() != QNetworkReply::NoError) {
            finishSharedScan(status > 0
                ? tr("Could not inspect folder (HTTP %1).").arg(status)
                : reply->errorString());
            return;
        }
        QVariantList entries;
        QByteArray selfEtag;
        QString failure;
        if (!parseFiles(reply->readAll(), directory, &entries, &failure, true, &selfEtag)) {
            finishSharedScan(failure);
            return;
        }
        if (directory.isEmpty()) {
            m_sharedRemoteRootEtag = selfEtag;
            if (m_sharedBase.remoteScanPending
                && selfEtag == m_sharedBase.scanRootEtag
                && SyncPlanner::hasStrongEtag(selfEtag)) {
                m_sharedRemoteFiles = m_sharedBase.scanFiles;
                m_sharedRemoteDirectories = m_sharedBase.scanDirectories;
                m_sharedVisitedDirectories = m_sharedBase.scanVisitedDirectories;
                for (const QString &pending : m_sharedBase.scanPendingDirectories)
                    m_sharedScanDirectories.enqueue(pending);
                for (auto it = m_sharedRemoteDirectories.cbegin();
                     it != m_sharedRemoteDirectories.cend(); ++it) {
                    m_sharedScanEntries.enqueue(QVariantMap{
                        {QStringLiteral("path"), it.key()},
                        {QStringLiteral("isDirectory"), true}});
                }
                for (auto it = m_sharedRemoteFiles.cbegin();
                     it != m_sharedRemoteFiles.cend(); ++it) {
                    m_sharedScanEntries.enqueue(QVariantMap{
                        {QStringLiteral("path"), it.key()},
                        {QStringLiteral("isDirectory"), false},
                        {QStringLiteral("etag"), QString::fromUtf8(it.value().etag)}});
                }
                scheduleSharedScan(true);
                return;
            }
            m_sharedBase.remoteScanPending = false;
            m_sharedBase.scanFiles.clear();
            m_sharedBase.scanDirectories.clear();
            m_sharedBase.scanPendingDirectories.clear();
            m_sharedBase.scanVisitedDirectories.clear();
            if (m_sharedBase.remoteIndexValid && SyncPlanner::hasStrongEtag(selfEtag)
                && selfEtag == m_sharedBase.remoteRootEtag) {
                restoreSharedRemoteSubtree(QString());
                scheduleSharedScan(true);
                return;
            }
        } else {
            m_sharedRemoteDirectories[directory].etag = selfEtag;
        }
        for (const QVariant &value : entries) {
            const QVariantMap entry = value.toMap();
            const QString path = entry.value(QStringLiteral("path")).toString();
            if (m_sharedRemoteFiles.contains(path)
                || m_sharedRemoteDirectories.contains(path)) {
                finishSharedScan(tr("Nextcloud returned a duplicate file or folder."));
                return;
            }
            SyncPlanner::Remote remote;
            remote.etag = entry.value(QStringLiteral("etag")).toString().toUtf8();
            remote.size = entry.value(QStringLiteral("size")).toULongLong();
            remote.sizeKnown = entry.value(QStringLiteral("sizeKnown")).toBool();
            m_sharedScanEntries.enqueue(entry);
            if (entry.value(QStringLiteral("isDirectory")).toBool()) {
                m_sharedRemoteDirectories.insert(path, remote);
                const auto cached = m_sharedBase.remoteDirectories.constFind(path);
                if (m_sharedBase.remoteIndexValid
                    && cached != m_sharedBase.remoteDirectories.cend()
                    && SyncPlanner::hasStrongEtag(remote.etag)
                    && remote.etag == cached->etag) {
                    m_sharedVisitedDirectories.insert(path);
                    restoreSharedRemoteSubtree(path);
                } else {
                    m_sharedScanDirectories.enqueue(path);
                }
            } else {
                m_sharedRemoteFiles.insert(path, remote);
            }
        }
        ++m_sharedScanDirectoriesSinceCheckpoint;
        m_sharedScanDirectoryCompleted = true;
        scheduleSharedScan(true);
    });
}

bool NextcloudClient::saveSharedScanCheckpoint(QString *failure)
{
    m_sharedBase.remoteScanPending = true;
    m_sharedBase.scanRootEtag = m_sharedRemoteRootEtag;
    m_sharedBase.scanFiles = m_sharedRemoteFiles;
    m_sharedBase.scanDirectories = m_sharedRemoteDirectories;
    m_sharedBase.scanPendingDirectories = m_sharedScanDirectories;
    m_sharedBase.scanVisitedDirectories = m_sharedVisitedDirectories;
    if (!SharedState::save(QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                           m_accountId, m_sharedBase, failure))
        return false;
    m_sharedScanDirtyCount = 0;
    m_sharedScanDirectoriesSinceCheckpoint = 0;
    return true;
}

bool NextcloudClient::saveSharedScanProgress(QString *failure)
{
    if (!m_sharedScanDirtyCount)
        return true;
    if (!SharedState::save(QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                           m_accountId, m_sharedBase, failure))
        return false;
    m_sharedScanDirtyCount = 0;
    return true;
}

void NextcloudClient::processSharedScanEntries()
{
    if (!m_sharedScanBusy)
        return;
    QString failure;
    int processed = 0;
    while (!m_sharedScanEntries.isEmpty() && processed++ < 16) {
        const QVariantMap entry = m_sharedScanEntries.dequeue();
        const QString path = entry.value(QStringLiteral("path")).toString();
        const QString parent = parentPath(path);
        if (!parent.isEmpty() && (!m_sharedBase.directories.contains(parent)
                                  || !m_sharedLocalDirectories.contains(parent)))
            continue;
        if (entry.value(QStringLiteral("isDirectory")).toBool()) {
            if (m_sharedBase.directories.contains(path) || m_sharedBase.files.contains(path)
                || m_sharedLocalFiles.contains(path))
                continue;
            if (m_sharedLocalDirectories.contains(path)) {
                if (!SharedSnapshot::containsDirectory(m_sharedRoot, path, &failure))
                    break;
            } else {
                if (!SharedSnapshot::createDirectory(m_sharedRoot, path, &failure))
                    break;
                m_sharedLocalDirectories.insert(path);
            }
            m_sharedBase.directories.insert(path);
            ++m_sharedScanDirtyCount;
        } else {
            const QByteArray etag = entry.value(QStringLiteral("etag")).toString().toUtf8();
            if (m_sharedBase.files.contains(path) || m_sharedBase.directories.contains(path)
                || m_sharedLocalFiles.contains(path) || m_sharedLocalDirectories.contains(path)
                || !SyncPlanner::hasStrongEtag(etag))
                continue;
            QByteArray hash;
            if (!SharedSnapshot::isFileAbsent(m_sharedRoot, path, &failure)
                || !SharedSnapshot::createPlaceholder(m_sharedRoot, m_accountId, path,
                                                       m_cacheRoot, &hash, &failure))
                break;
            SyncPlanner::Baseline baseline;
            baseline.etag = etag;
            baseline.hash = hash;
            m_sharedBase.files.insert(path, baseline);
            SyncPlanner::Local local;
            local.kind = SyncPlanner::Placeholder;
            local.hash = hash;
            m_sharedLocalFiles.insert(path, local);
            ++m_sharedScanDirtyCount;
        }
        if (m_sharedScanDirtyCount >= 64 && !saveSharedScanProgress(&failure))
            break;
    }
    if (!failure.isEmpty()) {
        QString saveError;
        if (!saveSharedScanProgress(&saveError))
            failure += QLatin1Char(' ') + saveError;
        finishSharedScan(failure);
        return;
    }
    if (m_sharedScanEntries.isEmpty() && m_sharedScanDirectoryCompleted) {
        m_sharedScanDirectoryCompleted = false;
        if (!m_sharedScanDirectories.isEmpty()
            && SyncPlanner::hasStrongEtag(m_sharedRemoteRootEtag)
            && (!m_sharedBase.remoteScanPending || m_sharedScanDirectoriesSinceCheckpoint >= 16)
            && !saveSharedScanCheckpoint(&failure)) {
            finishSharedScan(tr("Could not save the scan checkpoint: %1").arg(failure));
            return;
        }
    }
    scheduleSharedScan(!m_sharedScanEntries.isEmpty());
}

void NextcloudClient::finishSharedScan(const QString &failure)
{
    if (!m_sharedScanBusy)
        return;
    if (failure.isEmpty() && !m_independentCopiesProcessed) {
        m_independentCopiesProcessed = true;
        startIndependentCopySync();
        return;
    }
    QString finalFailure = failure;
    if (failure.isEmpty()) {
        m_sharedBase.remoteScanPending = false;
        m_sharedBase.scanFiles.clear();
        m_sharedBase.scanDirectories.clear();
        m_sharedBase.scanPendingDirectories.clear();
        m_sharedBase.scanVisitedDirectories.clear();
        m_sharedBase.remoteIndexValid = true;
        m_sharedBase.remoteRootEtag = m_sharedRemoteRootEtag;
        m_sharedBase.remoteFiles = m_sharedRemoteFiles;
        m_sharedBase.remoteDirectories = m_sharedRemoteDirectories;
        QString stateError;
        if (QFileInfo::exists(m_sharedRoot)
            && !SharedState::save(QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                  m_accountId, m_sharedBase, &stateError)) {
            finishSharedScan(tr("Could not save the server sync index: %1").arg(stateError));
            return;
        }
        m_sharedScanDirtyCount = 0;
    } else if (m_sharedScanDirtyCount) {
        QString stateError;
        if (!saveSharedScanProgress(&stateError))
            finalFailure += tr(" Could not save partial sync progress: %1").arg(stateError);
    }
    m_sharedScanBusy = false;
    if (!finalFailure.isEmpty()) {
        m_openAfterReviewPath.clear();
        m_placeholderOpening = false;
        m_placeholderSelected.clear();
        m_sharedApplyPending = false;
        m_sharedApplyLock.reset();
        m_sharedReviewFingerprint.clear();
        m_sharedChanges.clear();
        m_sharedPlan.clear();
        setErrorMessage(finalFailure);
        emit sharedScanChanged();
        if (m_isBackgroundSync)
            finishBackgroundSharedScan(false, finalFailure);
        return;
    }
    QLockFile pinsLock(QDir(m_cacheRoot).filePath(QStringLiteral("pins.lock")));
    if (!pinsLock.tryLock(1000)) {
        setErrorMessage(tr("The offline list is busy. Please try syncing again."));
        m_openAfterReviewPath.clear();
        m_placeholderOpening = false;
        m_placeholderSelected.clear();
        m_sharedApplyPending = false;
        m_sharedApplyLock.reset();
        emit sharedScanChanged();
        if (m_isBackgroundSync)
            finishBackgroundSharedScan(false, m_errorMessage);
        return;
    }
    QSettings pinSettings;
    pinSettings.sync();
    if (pinSettings.status() != QSettings::NoError) {
        setErrorMessage(tr("The offline list could not be read."));
        m_openAfterReviewPath.clear();
        m_placeholderOpening = false;
        m_placeholderSelected.clear();
        m_sharedApplyPending = false;
        m_sharedApplyLock.reset();
        emit sharedScanChanged();
        if (m_isBackgroundSync)
            finishBackgroundSharedScan(false, m_errorMessage);
        return;
    }
    m_sharedPinRevision = pinSettings.value(
        accountSetting(QStringLiteral("offline/pinRevision")), 0).toULongLong();
    if (!m_isBackgroundSync)
        emit listingRefreshRequested();
    m_sharedPlan = SyncPlanner::compare(m_sharedBase.files, m_sharedRemoteFiles,
                                       m_sharedLocalFiles);
    for (auto it = m_independentCopyMaterializations.cbegin();
         it != m_independentCopyMaterializations.cend(); ++it) {
        const auto remote = m_sharedRemoteFiles.constFind(it.key());
        bool conflict = remote == m_sharedRemoteFiles.cend()
            || !SyncPlanner::hasStrongEtag(remote->etag);
        for (const QString &recordPath : it.value()) {
            QFile record(recordPath);
            if (!record.open(QIODevice::ReadOnly)) {
                m_sharedApplyLock.reset();
                setErrorMessage(tr("Could not read the opened file synchronization state."));
                emit sharedScanChanged();
                if (m_isBackgroundSync)
                    finishBackgroundSharedScan(false, m_errorMessage);
                return;
            }
            const QJsonDocument document = QJsonDocument::fromJson(record.readAll());
            const QJsonObject data = document.object();
            if (!document.isObject() || data.value(QStringLiteral("path")).toString() != it.key()) {
                m_sharedApplyLock.reset();
                setErrorMessage(tr("The opened file synchronization state is invalid."));
                emit sharedScanChanged();
                if (m_isBackgroundSync)
                    finishBackgroundSharedScan(false, m_errorMessage);
                return;
            }
            const QByteArray etag = data.value(QStringLiteral("etag")).toString().toLatin1();
            const QString copyPath = QDir(QDir(QFileInfo(m_sharedRoot).absolutePath())
                .filePath(data.value(QStringLiteral("folder")).toString()))
                .filePath(QFileInfo(it.key()).fileName());
            const bool unchangedEarlierCopy = m_independentCopyUploadedPaths.contains(it.key())
                && !m_independentCopyLocations.value(it.key()).contains(copyPath);
            if (!SyncPlanner::hasStrongEtag(etag) || remote == m_sharedRemoteFiles.cend()
                || (remote->etag != etag && !unchangedEarlierCopy))
                conflict = true;
        }
        if (conflict) {
            m_independentCopyConflicts.insert(it.key());
            m_independentCopyLocations[it.key()] = m_independentCopyMaterializationLocations.value(it.key());
        }
    }
    const QStringList pendingPaths = m_independentCopyMaterializations.keys();
    for (const QString &path : pendingPaths) {
        const auto base = m_sharedBase.files.constFind(path);
        const auto local = m_sharedLocalFiles.constFind(path);
        const auto remote = m_sharedRemoteFiles.constFind(path);
        if (m_independentCopyConflicts.contains(path)
            || base == m_sharedBase.files.cend() || !base->materialized
            || local == m_sharedLocalFiles.cend() || local->kind != SyncPlanner::File
            || base->hash != local->hash || remote == m_sharedRemoteFiles.cend()
            || base->etag != remote->etag)
            continue;
        QString stateError;
        if (!finishIndependentCopyMaterialization(path, &stateError)) {
            m_sharedApplyLock.reset();
            setErrorMessage(stateError);
            emit sharedScanChanged();
            if (m_isBackgroundSync)
                finishBackgroundSharedScan(false, stateError);
            return;
        }
    }
    for (const QString &path : m_independentCopyConflicts) {
        bool found = false;
        for (SyncPlanner::Change &change : m_sharedPlan) {
            if (change.path == path) {
                change.action = SyncPlanner::Conflict;
                found = true;
            }
        }
        if (!found)
            m_sharedPlan.append(SyncPlanner::Change{
                path, SyncPlanner::Conflict, QByteArray(), QByteArray()});
    }
    for (SyncPlanner::Change &change : m_sharedPlan) {
        if (!isPinned(change.path) && !m_independentCopyMaterializations.contains(change.path))
            continue;
        if (change.action == SyncPlanner::CreatePlaceholder)
            change.action = SyncPlanner::CreatePinnedPlaceholder;
        else if (change.action == SyncPlanner::UpdatePlaceholder)
            change.action = SyncPlanner::Download;
    }
    for (auto it = m_sharedLocalFiles.cbegin(); it != m_sharedLocalFiles.cend(); ++it) {
        const auto base = m_sharedBase.files.constFind(it.key());
        const auto remote = m_sharedRemoteFiles.constFind(it.key());
        if (it->kind != SyncPlanner::Placeholder
            || (!isPinned(it.key()) && !m_independentCopyMaterializations.contains(it.key()))
            || m_independentCopyConflicts.contains(it.key())
            || base == m_sharedBase.files.cend() || remote == m_sharedRemoteFiles.cend()
            || base->materialized || base->hash != it->hash || base->etag != remote->etag
            || !SyncPlanner::hasStrongEtag(remote->etag))
            continue;
        m_sharedPlan.append(SyncPlanner::Change{
            it.key(), SyncPlanner::Download, remote->etag, it->hash});
    }
    const QVector<SyncPlanner::Change> directories = SyncPlanner::compareDirectories(
        m_sharedBase.directories, m_sharedRemoteDirectories,
        m_sharedLocalDirectories, m_sharedPlan);
    m_sharedPlan += directories;
    QSet<QString> typeConflicts;
    for (const SyncPlanner::Change &directory : directories) {
        if (directory.action == SyncPlanner::Conflict)
            typeConflicts.insert(directory.path);
    }
    for (auto it = m_sharedRemoteFiles.cbegin(); it != m_sharedRemoteFiles.cend(); ++it) {
        if (m_sharedLocalDirectories.contains(it.key()))
            typeConflicts.insert(it.key());
    }
    for (auto it = m_sharedRemoteDirectories.cbegin();
         it != m_sharedRemoteDirectories.cend(); ++it) {
        if (m_sharedLocalFiles.contains(it.key()))
            typeConflicts.insert(it.key());
    }
    for (const QString &path : typeConflicts) {
        bool found = false;
        for (SyncPlanner::Change &change : m_sharedPlan) {
            if (change.path == path || change.path.startsWith(path + QLatin1Char('/'))) {
                change.action = SyncPlanner::Conflict;
                found = found || change.path == path;
            }
        }
        if (!found)
            m_sharedPlan.append(SyncPlanner::Change{
                path, SyncPlanner::Conflict, QByteArray(), QByteArray()});
    }
    m_sharedChanges.clear();
    for (const SyncPlanner::Change &change : m_sharedPlan) {
        QVariantMap item{
            {QStringLiteral("path"), change.path},
            {QStringLiteral("action"), sharedActionName(change.action)}};
        if (change.action == SyncPlanner::Conflict && sharedTypeConflictRequiresRecovery(change.path))
            item.insert(QStringLiteral("replaceLocalFolder"), true);
        if (change.action == SyncPlanner::Conflict
            && m_independentCopyMaterializations.contains(change.path)
            && !m_sharedRemoteFiles.contains(change.path))
            item.insert(QStringLiteral("restoreMissingOpenedFile"), true);
        if (change.action == SyncPlanner::Conflict && m_independentCopyConflicts.contains(change.path))
            item.insert(QStringLiteral("copyLocations"), m_independentCopyLocations.value(change.path));
        m_sharedChanges.append(item);
    }
    m_sharedReviewFingerprint = sharedSnapshotFingerprint();
    pinsLock.unlock();
    emit sharedScanChanged();
    if (m_placeholderOpening) {
        const QStringList paths = SyncPlanner::placeholderDownloads(
            m_placeholderSelected, m_sharedBase.files, m_sharedRemoteFiles, m_sharedLocalFiles);
        if (paths.isEmpty()) {
            m_placeholderOpening = false;
            m_placeholderSelected.clear();
            m_sharedApplyLock.reset();
            setErrorMessage(tr("The placeholder or server file changed. Review synchronization first."));
            emit sharedScanChanged();
            return;
        }
        m_sharedDownloadQueue.clear();
        for (const QString &path : paths) {
            m_sharedDownloadQueue.enqueue(SyncPlanner::Change{
                path, SyncPlanner::Download, m_sharedRemoteFiles.value(path).etag,
                m_sharedLocalFiles.value(path).hash});
        }
        m_sharedApplyPending = true;
        setSyncing(true);
        emit sharedScanChanged();
        applyNextSharedDownload();
        return;
    }
    if (!m_openAfterReviewPath.isEmpty()) {
        const QString selected = m_openAfterReviewPath;
        const QStringList paths = SyncPlanner::placeholderDownloads(
            selected, m_sharedBase.files, m_sharedRemoteFiles, m_sharedLocalFiles);
        if (!paths.isEmpty()) {
            m_openAfterReviewPath.clear();
            m_placeholderSelected = selected;
            m_placeholderOpening = true;
            m_sharedDownloadQueue.clear();
            for (const QString &path : paths) {
                m_sharedDownloadQueue.enqueue(SyncPlanner::Change{
                    path, SyncPlanner::Download, m_sharedRemoteFiles.value(path).etag,
                    m_sharedLocalFiles.value(path).hash});
            }
            m_sharedApplyPending = true;
            setSyncing(true);
            emit sharedScanChanged();
            applyNextSharedDownload();
            return;
        }
    }
    QVector<SyncPlanner::Change> automatic;
    m_sharedDeferredPlan.clear();
    for (const SyncPlanner::Change &change : m_sharedPlan) {
        switch (change.action) {
        case SyncPlanner::DeleteLocal:
        case SyncPlanner::DeleteRemote:
        case SyncPlanner::DeleteLocalDirectory:
        case SyncPlanner::DeleteRemoteDirectory:
        case SyncPlanner::RemoveMissingRecord:
        case SyncPlanner::RemoveMissingDirectoryRecord:
        case SyncPlanner::Conflict:
            m_sharedDeferredPlan.append(change);
            break;
        default:
            automatic.append(change);
            break;
        }
    }
    if (!automatic.isEmpty()) {
        m_sharedPlan = automatic;
        m_sharedAutoApply = true;
        m_sharedApplyPending = true;
        emit sharedScanChanged();
        applyReviewedSharedSync();
        return;
    }
    if (m_isBackgroundSync) {
        if (m_sharedChanges.isEmpty())
            finishPinReconciliation();
        finishBackgroundSharedScan(true);
        return;
    }
    if (m_sharedChanges.isEmpty()) {
        setSyncStatus(tr("The shared folder has no pending changes."), false);
        finishPinReconciliation();
        QSettings settings;
        settings.setValue(accountSetting(QStringLiteral("shared/lastApplied")),
                          QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
        settings.sync();
        if (settings.status() != QSettings::NoError)
            setErrorMessage(tr("The sync status could not be saved."));
        if (!m_openAfterReviewPath.isEmpty()) {
            m_openAfterReviewPath.clear();
            setErrorMessage(tr("The file is no longer available. Review the changes again."));
        }
        emit sharedScanChanged();
    } else {
        emit sharedReviewReady();
    }
    m_sharedApplyLock.reset();
}

QByteArray NextcloudClient::sharedSnapshotFingerprint() const
{
    QByteArray data;
    QDataStream stream(&data, QIODevice::WriteOnly);
    stream.setVersion(QDataStream::Qt_5_6);
    stream << m_accountId << m_sharedRoot << m_sharedPinRevision;
    stream << quint32(m_sharedBase.files.size());
    for (auto it = m_sharedBase.files.cbegin(); it != m_sharedBase.files.cend(); ++it)
        stream << it.key() << it.value().materialized << it.value().etag << it.value().hash;
    QStringList dirs = m_sharedBase.directories.values();
    dirs.sort();
    stream << dirs;
    stream << quint32(m_sharedRemoteFiles.size());
    for (auto it = m_sharedRemoteFiles.cbegin(); it != m_sharedRemoteFiles.cend(); ++it)
        stream << it.key() << it.value().etag << it.value().size << it.value().sizeKnown;
    stream << quint32(m_sharedRemoteDirectories.size());
    for (auto it = m_sharedRemoteDirectories.cbegin(); it != m_sharedRemoteDirectories.cend(); ++it)
        stream << it.key() << it.value().etag;
    stream << quint32(m_sharedLocalFiles.size());
    for (auto it = m_sharedLocalFiles.cbegin(); it != m_sharedLocalFiles.cend(); ++it)
        stream << it.key() << qint32(it.value().kind) << it.value().hash;
    dirs = m_sharedLocalDirectories.values();
    dirs.sort();
    stream << dirs;
    return QCryptographicHash::hash(data, QCryptographicHash::Sha256);
}

void NextcloudClient::finishPinReconciliation()
{
    QLockFile lock(QDir(m_cacheRoot).filePath(QStringLiteral("pins.lock")));
    if (!lock.tryLock(1000)) {
        setErrorMessage(tr("The offline list is busy. Please try syncing again."));
        return;
    }
    QSettings settings;
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        setErrorMessage(tr("The offline list could not be read."));
        return;
    }
    const quint64 revision = settings.value(
        accountSetting(QStringLiteral("offline/pinRevision")), 0).toULongLong();
    if (revision != m_sharedPinRevision) {
        lock.unlock();
        queuePinReconciliation();
        return;
    }
    settings.remove(accountSetting(QStringLiteral("offline/pinsDirty")));
    settings.setValue(accountSetting(QStringLiteral("offline/syncComplete")), true);
    settings.setValue(accountSetting(QStringLiteral("offline/syncFailed")), false);
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        setErrorMessage(tr("The sync state could not be saved."));
        return;
    }
    emit offlineListSyncedChanged();
}

QStringList NextcloudClient::sharedTypeConflictRoots() const
{
    QSet<QString> candidates;
    for (auto it = m_sharedRemoteFiles.cbegin(); it != m_sharedRemoteFiles.cend(); ++it) {
        if (m_sharedLocalDirectories.contains(it.key()))
            candidates.insert(it.key());
    }
    for (auto it = m_sharedRemoteDirectories.cbegin(); it != m_sharedRemoteDirectories.cend(); ++it) {
        if (m_sharedLocalFiles.contains(it.key()))
            candidates.insert(it.key());
    }
    QStringList paths = candidates.values();
    paths.sort();
    QStringList roots;
    for (const QString &path : paths) {
        bool nested = false;
        for (const QString &root : roots)
            nested = nested || path.startsWith(root + QLatin1Char('/'));
        if (!nested)
            roots.append(path);
    }
    return roots;
}

bool NextcloudClient::sharedTypeConflictRequiresRecovery(const QString &path) const
{
    if (!m_sharedRemoteFiles.contains(path) || !m_sharedLocalDirectories.contains(path))
        return false;
    const QString prefix = path + QLatin1Char('/');
    for (auto it = m_sharedLocalFiles.cbegin(); it != m_sharedLocalFiles.cend(); ++it) {
        if (it.key().startsWith(prefix) && it->kind == SyncPlanner::Placeholder)
            return true;
    }
    return false;
}

bool NextcloudClient::resolveSharedTypeConflicts(const QStringList &roots, QString *error)
{
    if (roots.isEmpty())
        return true;
    const auto within = [](const QString &path, const QString &root) {
        return path == root || path.startsWith(root + QLatin1Char('/'));
    };
    QMap<QString, SyncPlanner::Local> local;
    QSet<QString> directories;
    if (!SharedSnapshot::scan(m_sharedRoot, m_accountId, &local, &directories, error))
        return false;
    QMap<QString, QString> destinations;
    QSet<QString> recoveryRoots;
    for (const QString &root : roots) {
        for (const QString &path : m_independentCopyConflicts) {
            if (within(path, root) || within(root, path)) {
                *error = tr("An opened file has a file/folder type conflict. Review the path again.");
                return false;
            }
        }
        for (auto it = m_independentCopyMaterializations.cbegin();
             it != m_independentCopyMaterializations.cend(); ++it) {
            if (within(it.key(), root) || within(root, it.key())) {
                *error = tr("An opened file has a file/folder type conflict. Review the path again.");
                return false;
            }
        }
        for (auto it = local.cbegin(); it != local.cend(); ++it) {
            if (!within(it.key(), root))
                continue;
            const auto reviewed = m_sharedLocalFiles.constFind(it.key());
            if (reviewed == m_sharedLocalFiles.cend()
                || reviewed->kind != it->kind || reviewed->hash != it->hash) {
                *error = tr("Local files changed after review. Review the changes again.");
                return false;
            }
            if (it->kind == SyncPlanner::Placeholder
                && !sharedTypeConflictRequiresRecovery(root)) {
                *error = tr("A conflicting folder contains placeholders that cannot be moved safely.");
                return false;
            }
        }
        for (auto it = m_sharedLocalFiles.cbegin(); it != m_sharedLocalFiles.cend(); ++it) {
            if (within(it.key(), root) && !local.contains(it.key())) {
                *error = tr("Local files changed after review. Review the changes again.");
                return false;
            }
        }
        for (const QString &path : directories) {
            if (within(path, root) && !m_sharedLocalDirectories.contains(path)) {
                *error = tr("Local files changed after review. Review the changes again.");
                return false;
            }
        }
        for (const QString &path : m_sharedLocalDirectories) {
            if (within(path, root) && !directories.contains(path)) {
                *error = tr("Local files changed after review. Review the changes again.");
                return false;
            }
        }
        if (sharedTypeConflictRequiresRecovery(root)) {
            recoveryRoots.insert(root);
            destinations.insert(root, QStringLiteral("folder-conflict-")
                + QUuid::createUuid().toString().mid(1, 36));
            continue;
        }
        const QString suffix = m_sharedLocalDirectories.contains(root)
            ? QString() : QFileInfo(root).suffix();
        const QString target = root + QStringLiteral(".conflict-")
            + QUuid::createUuid().toString().mid(1, 36)
            + (suffix.isEmpty() ? QString() : QStringLiteral(".") + suffix);
        if (local.contains(target) || directories.contains(target)
            || m_sharedRemoteFiles.contains(target) || m_sharedRemoteDirectories.contains(target)) {
            *error = tr("The conflict destination already exists.");
            return false;
        }
        destinations.insert(root, target);
    }

    SharedState::State saved;
    if (SharedState::load(QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                          m_accountId, &saved, error) != SharedState::Loaded)
        return false;
    for (const QString &root : roots) {
        for (auto it = m_sharedBase.files.cbegin(); it != m_sharedBase.files.cend(); ++it) {
            if (!within(it.key(), root))
                continue;
            const auto other = saved.files.constFind(it.key());
            if (other == saved.files.cend() || other->etag != it->etag
                || other->hash != it->hash || other->materialized != it->materialized) {
                *error = tr("The sync state changed. Review the changes again.");
                return false;
            }
        }
        for (auto it = saved.files.cbegin(); it != saved.files.cend(); ++it) {
            if (within(it.key(), root) && !m_sharedBase.files.contains(it.key())) {
                *error = tr("The sync state changed. Review the changes again.");
                return false;
            }
        }
        for (const QString &path : saved.directories) {
            if (within(path, root) && !m_sharedBase.directories.contains(path)) {
                *error = tr("The sync state changed. Review the changes again.");
                return false;
            }
        }
        for (const QString &path : m_sharedBase.directories) {
            if (within(path, root) && !saved.directories.contains(path)) {
                *error = tr("The sync state changed. Review the changes again.");
                return false;
            }
        }
    }
    SharedState::State revised = m_sharedBase;
    for (const QString &root : roots) {
        for (auto it = revised.files.begin(); it != revised.files.end();) {
            if (within(it.key(), root))
                it = revised.files.erase(it);
            else
                ++it;
        }
        for (auto it = revised.directories.begin(); it != revised.directories.end();) {
            if (within(*it, root))
                it = revised.directories.erase(it);
            else
                ++it;
        }
    }
    revised.remoteIndexValid = false;
    revised.remoteRootEtag.clear();
    revised.remoteScanPending = false;
    revised.scanFiles.clear();
    revised.scanDirectories.clear();
    revised.scanPendingDirectories.clear();
    revised.scanVisitedDirectories.clear();
    if (!SharedState::save(QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                           m_accountId, revised, error))
        return false;
    m_sharedBase = revised;
    for (const QString &root : roots) {
        if (recoveryRoots.contains(root)) {
            if (!SharedSnapshot::quarantineDirectory(m_sharedRoot, root, destinations.value(root),
                                                     error))
                return false;
            continue;
        }
        const bool directory = m_sharedLocalDirectories.contains(root);
        if (!SharedSnapshot::moveToSibling(m_sharedRoot, root, destinations.value(root),
                                           directory, error))
            return false;
    }
    if (!SharedSnapshot::scan(m_sharedRoot, m_accountId,
                              &m_sharedLocalFiles, &m_sharedLocalDirectories, error))
        return false;
    for (const QString &root : roots) {
        if (recoveryRoots.contains(root)) {
            for (auto it = m_sharedLocalFiles.cbegin(); it != m_sharedLocalFiles.cend(); ++it) {
                if (within(it.key(), root)) {
                    *error = tr("Local files changed after review. Review the changes again.");
                    return false;
                }
            }
            for (const QString &path : m_sharedLocalDirectories) {
                if (within(path, root)) {
                    *error = tr("Local files changed after review. Review the changes again.");
                    return false;
                }
            }
            continue;
        }
        const QString target = destinations.value(root);
        for (auto it = local.cbegin(); it != local.cend(); ++it) {
            if (!within(it.key(), root))
                continue;
            const auto actual = m_sharedLocalFiles.constFind(target + it.key().mid(root.size()));
            if (actual == m_sharedLocalFiles.cend()
                || actual->kind != it->kind || actual->hash != it->hash) {
                *error = tr("Local files changed after review. Review the changes again.");
                return false;
            }
        }
        for (auto it = m_sharedLocalFiles.cbegin(); it != m_sharedLocalFiles.cend(); ++it) {
            if (within(it.key(), root)
                || (within(it.key(), target)
                    && !local.contains(root + it.key().mid(target.size())))) {
                *error = tr("Local files changed after review. Review the changes again.");
                return false;
            }
        }
        for (const QString &path : directories) {
            if (within(path, root)
                && !m_sharedLocalDirectories.contains(target + path.mid(root.size()))) {
                *error = tr("Local files changed after review. Review the changes again.");
                return false;
            }
        }
        for (const QString &path : m_sharedLocalDirectories) {
            if (within(path, root)
                || (within(path, target)
                    && !directories.contains(root + path.mid(target.size())))) {
                *error = tr("Local files changed after review. Review the changes again.");
                return false;
            }
        }
    }
    m_localMonitor.reset();
    const auto affected = [&roots, &destinations, &recoveryRoots, &within](const QString &path) {
        for (const QString &root : roots) {
            if (within(path, root)
                || (!recoveryRoots.contains(root) && within(path, destinations.value(root))))
                return true;
        }
        return false;
    };
    QVector<SyncPlanner::Change> plan;
    for (const SyncPlanner::Change &change : m_sharedPlan) {
        if (!affected(change.path))
            plan.append(change);
    }
    const QVector<SyncPlanner::Change> files = SyncPlanner::compare(
        m_sharedBase.files, m_sharedRemoteFiles, m_sharedLocalFiles);
    for (SyncPlanner::Change change : files) {
        if (!affected(change.path))
            continue;
        if (isPinned(change.path) || m_independentCopyMaterializations.contains(change.path)) {
            if (change.action == SyncPlanner::CreatePlaceholder)
                change.action = SyncPlanner::CreatePinnedPlaceholder;
            else if (change.action == SyncPlanner::UpdatePlaceholder)
                change.action = SyncPlanner::Download;
        }
        plan.append(change);
    }
    const QVector<SyncPlanner::Change> directoryChanges = SyncPlanner::compareDirectories(
        m_sharedBase.directories, m_sharedRemoteDirectories, m_sharedLocalDirectories, plan);
    for (const SyncPlanner::Change &change : directoryChanges) {
        if (affected(change.path))
            plan.append(change);
    }
    for (const SyncPlanner::Change &change : plan) {
        if (change.action == SyncPlanner::Conflict
            && !m_independentCopyConflicts.contains(change.path)) {
            *error = tr("This sync includes changes that cannot yet be applied safely.");
            return false;
        }
    }
    m_sharedPlan = plan;
    return true;
}

void NextcloudClient::confirmSharedSync()
{
    if (!onlineReady() || !m_persistentFeaturesAvailable || m_sharedScanBusy
        || m_sharedApplyPending || m_syncing || m_fileOperationInProgress
        || m_backgroundSyncing || m_sharedPlan.isEmpty()
        || m_sharedReviewFingerprint.isEmpty()) {
        setErrorMessage(tr("Review the current changes before syncing."));
        return;
    }
    const QStringList typeRoots = sharedTypeConflictRoots();
    for (const SyncPlanner::Change &change : m_sharedPlan) {
        bool typeConflict = false;
        for (const QString &root : typeRoots)
            typeConflict = typeConflict || change.path == root
                || change.path.startsWith(root + QLatin1Char('/'));
        if (change.action == SyncPlanner::Conflict
            && ((!typeConflict && !m_independentCopyConflicts.contains(change.path))
                || (m_independentCopyConflicts.contains(change.path)
                    && independentPathTypeConflict(change.path)))) {
            setErrorMessage(tr("This sync includes changes that cannot yet be applied safely."));
            return;
        }
    }
    m_sharedApplyLock.reset(new QLockFile(QDir(m_cacheRoot).filePath(QStringLiteral("sync.lock"))));
    if (!m_sharedApplyLock->tryLock()) {
        m_sharedApplyLock.reset();
        setErrorMessage(tr("Another file operation is already in progress."));
        return;
    }
    SharedState::State saved;
    QString failure;
    if (SharedState::load(QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                          m_accountId, &saved, &failure) != SharedState::Loaded) {
        m_sharedApplyLock.reset();
        setErrorMessage(tr("Could not verify the shared sync state: %1").arg(failure));
        return;
    }
    QLockFile pinsLock(QDir(m_cacheRoot).filePath(QStringLiteral("pins.lock")));
    if (!pinsLock.tryLock(1000)) {
        m_sharedApplyLock.reset();
        setErrorMessage(tr("The offline list is busy. Please try syncing again."));
        return;
    }
    QSettings settings;
    settings.sync();
    if (settings.status() != QSettings::NoError
        || settings.value(accountSetting(QStringLiteral("offline/pinRevision")), 0).toULongLong()
               != m_sharedPinRevision) {
        m_sharedApplyLock.reset();
        setErrorMessage(tr("The offline list changed. Review the changes again."));
        return;
    }
    m_sharedDeletionValidationQueue.clear();
    m_sharedDirectoriesChangedByDeletion.clear();
    for (const SyncPlanner::Change &change : m_sharedPlan) {
        const bool directory = change.action == SyncPlanner::DeleteLocalDirectory
            || change.action == SyncPlanner::DeleteRemoteDirectory
            || change.action == SyncPlanner::RemoveMissingDirectoryRecord;
        if (directory) {
            if (saved.directories.contains(change.path)
                != m_sharedBase.directories.contains(change.path)) {
                m_sharedApplyLock.reset();
                setErrorMessage(tr("The sync state changed. Review the changes again."));
                return;
            }
        } else {
            const auto before = m_sharedBase.files.constFind(change.path);
            const auto now = saved.files.constFind(change.path);
            if ((before == m_sharedBase.files.cend()) != (now == saved.files.cend())
                || (before != m_sharedBase.files.cend()
                    && (before->materialized != now->materialized
                        || before->etag != now->etag || before->hash != now->hash))) {
                m_sharedApplyLock.reset();
                setErrorMessage(tr("The sync state changed. Review the changes again."));
                return;
            }
        }
        if (change.action == SyncPlanner::DeleteLocal
            || change.action == SyncPlanner::DeleteLocalDirectory
            || change.action == SyncPlanner::RemoveMissingRecord
            || change.action == SyncPlanner::RemoveMissingDirectoryRecord)
            m_sharedDeletionValidationQueue.enqueue(change);
    }
    if (!resolveSharedTypeConflicts(typeRoots, &failure)) {
        m_sharedApplyLock.reset();
        setErrorMessage(failure);
        return;
    }
    m_sharedDeletionValidationQueue.clear();
    for (const SyncPlanner::Change &change : m_sharedPlan) {
        if (change.action == SyncPlanner::DeleteLocal
            || change.action == SyncPlanner::DeleteLocalDirectory
            || change.action == SyncPlanner::RemoveMissingRecord
            || change.action == SyncPlanner::RemoveMissingDirectoryRecord)
            m_sharedDeletionValidationQueue.enqueue(change);
    }
    m_sharedApplyPending = true;
    m_independentBranchesPrepared = false;
    setSyncing(true);
    pinsLock.unlock();
    emit sharedScanChanged();
    validateNextSharedDeletion();
}

void NextcloudClient::validateNextSharedDeletion()
{
    if (!m_sharedApplyPending)
        return;
    if (m_sharedDeletionValidationQueue.isEmpty()) {
        applyReviewedSharedSync();
        return;
    }
    verifySharedDeletion(m_sharedDeletionValidationQueue.dequeue(), [this]() {
        QTimer::singleShot(0, this, &NextcloudClient::validateNextSharedDeletion);
    });
}

void NextcloudClient::verifySharedDeletion(const SyncPlanner::Change &change,
                                          const std::function<void()> &onMissing)
{
    const bool directory = change.action == SyncPlanner::DeleteLocalDirectory
        || change.action == SyncPlanner::RemoveMissingDirectoryRecord;
    sendRequest(remoteUrl(change.path, directory), "PROPFIND", kListingBody, "0",
                [this, onMissing](QNetworkReply *reply) {
        if (!m_sharedApplyPending)
            return;
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QNetworkReply::NetworkError error = reply->error();
        if ((status != 404 && status != 410)
            || (error != QNetworkReply::NoError
                && error != QNetworkReply::ContentNotFoundError
                && error != QNetworkReply::ContentGoneError)) {
            finishSharedApply(false, tr("The server item is no longer confirmed deleted. Review the changes again."));
            return;
        }
        onMissing();
    }, true);
}

void NextcloudClient::cancelSharedReview()
{
    m_openAfterReviewPath.clear();
}

void NextcloudClient::applyReviewedSharedSync()
{
    setSyncing(true);
    if (!m_independentBranchesPrepared) {
        QString error;
        if (!prepareIndependentBranches(&error)) {
            finishSharedApply(false, error);
            return;
        }
        m_independentBranchesPrepared = true;
        for (const SyncPlanner::Change &change : m_sharedPlan) {
            if (change.action == SyncPlanner::Conflict
                && m_independentCopyConflicts.contains(change.path)) {
                applyNextIndependentBranch();
                return;
            }
        }
    }
    for (const SyncPlanner::Change &change : m_sharedPlan) {
        if (change.action != SyncPlanner::CreateLocalDirectory
            && change.action != SyncPlanner::AdoptDirectory
            && change.action != SyncPlanner::CreateRemoteDirectory
            && change.action != SyncPlanner::Upload
            && change.action != SyncPlanner::DeleteRemote
            && change.action != SyncPlanner::DeleteLocal
            && change.action != SyncPlanner::RemoveMissingRecord
            && change.action != SyncPlanner::RestoreRemoteAfterConflict
            && change.action != SyncPlanner::RestoreLocalAfterConflict
            && change.action != SyncPlanner::PreserveBothAfterConflict
            && change.action != SyncPlanner::RemoveMissingDirectoryRecord
            && change.action != SyncPlanner::DeleteLocalDirectory
            && change.action != SyncPlanner::DeleteRemoteDirectory
            && change.action != SyncPlanner::Download
            && change.action != SyncPlanner::CreatePlaceholder
            && change.action != SyncPlanner::CreatePinnedPlaceholder
            && change.action != SyncPlanner::AdoptPlaceholder
            && change.action != SyncPlanner::UpdatePlaceholder) {
            finishSharedApply(false, tr("This sync includes changes that cannot yet be applied safely."));
            return;
        }
    }
    QString failure;
    if (!QFileInfo::exists(m_sharedRoot)) {
        const QFileInfo root(m_sharedRoot);
        if (!SharedSnapshot::createDirectory(root.absolutePath(), root.fileName(), &failure)) {
            finishSharedApply(false, failure);
            return;
        }
    }
    bool stateDirty = false;
    for (const QString &directory : m_sharedLocalDirectories) {
        if (m_sharedRemoteDirectories.contains(directory)
            && !m_sharedBase.directories.contains(directory)) {
            m_sharedBase.directories.insert(directory);
            stateDirty = true;
        }
    }
    const QString statePath = QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json"));
    QList<SyncPlanner::Change> directories;
    QList<SyncPlanner::Change> remoteDirectories;
    QList<SyncPlanner::Change> uploads;
    QList<SyncPlanner::Change> deletes;
    QList<SyncPlanner::Change> localDeletes;
    QList<SyncPlanner::Change> missingRecords;
    QList<SyncPlanner::Change> downloads;
    QList<SyncPlanner::Change> localDirectoryDeletes;
    QList<SyncPlanner::Change> remoteDirectoryDeletes;
    QList<SyncPlanner::Change> files;
    for (const SyncPlanner::Change &change : m_sharedPlan) {
        if (change.action == SyncPlanner::CreateLocalDirectory)
            directories.append(change);
        else if (change.action == SyncPlanner::AdoptDirectory)
            continue;
        else if (change.action == SyncPlanner::CreateRemoteDirectory)
            remoteDirectories.append(change);
        else if (change.action == SyncPlanner::Upload
                 || change.action == SyncPlanner::RestoreLocalAfterConflict)
            uploads.append(change);
        else if (change.action == SyncPlanner::DeleteRemote)
            deletes.append(change);
        else if (change.action == SyncPlanner::DeleteLocal)
            localDeletes.append(change);
        else if (change.action == SyncPlanner::RemoveMissingRecord)
            missingRecords.append(change);
        else if (change.action == SyncPlanner::Download
                 || change.action == SyncPlanner::PreserveBothAfterConflict)
            downloads.append(change);
        else if (change.action == SyncPlanner::DeleteLocalDirectory
                 || change.action == SyncPlanner::RemoveMissingDirectoryRecord)
            localDirectoryDeletes.append(change);
        else if (change.action == SyncPlanner::DeleteRemoteDirectory)
            remoteDirectoryDeletes.append(change);
        else
            files.append(change);
    }
    std::sort(directories.begin(), directories.end(),
              [](const SyncPlanner::Change &a, const SyncPlanner::Change &b) {
        return a.path.count(QLatin1Char('/')) < b.path.count(QLatin1Char('/'));
    });
    bool success = true;
    for (const SyncPlanner::Change &change : missingRecords) {
        if (!success)
            break;
        if (!SharedSnapshot::isFileAbsent(m_sharedRoot, change.path, &failure)) {
            success = false;
            break;
        }
        m_sharedBase.files.remove(change.path);
        stateDirty = true;
    }
    for (const SyncPlanner::Change &change : directories) {
        if (!success)
            break;
        if (!SharedSnapshot::createDirectory(m_sharedRoot, change.path, &failure)) {
            success = false;
            break;
        }
        m_sharedBase.directories.insert(change.path);
        stateDirty = true;
    }
    if (success) {
        for (const SyncPlanner::Change &change : files) {
            SyncPlanner::Baseline baseline = m_sharedBase.files.value(change.path);
            if (change.action == SyncPlanner::CreatePlaceholder
                || change.action == SyncPlanner::CreatePinnedPlaceholder
                || change.action == SyncPlanner::RestoreRemoteAfterConflict) {
                QByteArray hash;
                if (!SharedSnapshot::isFileAbsent(m_sharedRoot, change.path, &failure)
                    || !SharedSnapshot::createPlaceholder(m_sharedRoot, m_accountId, change.path, m_cacheRoot,
                                                       &hash, &failure)) {
                    success = false;
                    break;
                }
                baseline.materialized = false;
                baseline.hash = hash;
            } else if (change.action == SyncPlanner::AdoptPlaceholder
                       || change.action == SyncPlanner::UpdatePlaceholder) {
                QString path;
                QByteArray hash;
                if (!SharedSnapshot::resolvePlaceholder(m_sharedRoot, m_accountId,
                        QDir(m_sharedRoot).filePath(change.path + QStringLiteral(".aurooo")),
                        &path, &hash, &failure)
                    || path != change.path || hash != change.expectedHash
                    || (change.action == SyncPlanner::UpdatePlaceholder
                        && (!m_sharedBase.files.contains(change.path)
                            || baseline.materialized || baseline.hash != hash))
                    || !SharedSnapshot::copyVerifiedFile(m_sharedRoot,
                        change.path + QStringLiteral(".aurooo"), hash, nullptr, &failure)) {
                    if (failure.isEmpty())
                        failure = tr("The placeholder changed after review.");
                    success = false;
                    break;
                }
                baseline.materialized = false;
                baseline.hash = hash;
            }
            baseline.etag = change.expectedEtag;
            m_sharedBase.files.insert(change.path, baseline);
            stateDirty = true;
            if (change.action == SyncPlanner::CreatePinnedPlaceholder
                || (change.action == SyncPlanner::AdoptPlaceholder
                    && m_independentCopyMaterializations.contains(change.path)))
                downloads.append(SyncPlanner::Change{change.path, SyncPlanner::Download,
                                                     change.expectedEtag, baseline.hash});
        }
    }
    if (stateDirty) {
        QString stateFailure;
        if (!SharedState::save(statePath, m_accountId, m_sharedBase, &stateFailure)) {
            failure = failure.isEmpty() ? stateFailure : failure + QLatin1Char(' ') + stateFailure;
            success = false;
        }
    }
    if (!success) {
        finishSharedApply(false, failure);
        return;
    }
    std::sort(remoteDirectories.begin(), remoteDirectories.end(),
              [](const SyncPlanner::Change &a, const SyncPlanner::Change &b) {
        return a.path.count(QLatin1Char('/')) < b.path.count(QLatin1Char('/'));
    });
    m_sharedRemoteDirectoryQueue.clear();
    for (const SyncPlanner::Change &change : remoteDirectories)
        m_sharedRemoteDirectoryQueue.enqueue(change);
    m_sharedUploadQueue.clear();
    for (const SyncPlanner::Change &change : uploads)
        m_sharedUploadQueue.enqueue(change);
    m_sharedDeleteQueue.clear();
    for (const SyncPlanner::Change &change : deletes)
        m_sharedDeleteQueue.enqueue(change);
    std::sort(remoteDirectoryDeletes.begin(), remoteDirectoryDeletes.end(),
              [](const SyncPlanner::Change &a, const SyncPlanner::Change &b) {
        return a.path.count(QLatin1Char('/')) > b.path.count(QLatin1Char('/'));
    });
    m_sharedRemoteDirectoryDeleteQueue.clear();
    for (const SyncPlanner::Change &change : remoteDirectoryDeletes)
        m_sharedRemoteDirectoryDeleteQueue.enqueue(change);
    m_sharedDownloadQueue.clear();
    for (const SyncPlanner::Change &change : downloads)
        m_sharedDownloadQueue.enqueue(change);
    m_sharedLocalDeleteQueue.clear();
    for (const SyncPlanner::Change &change : localDeletes)
        m_sharedLocalDeleteQueue.enqueue(change);
    std::sort(localDirectoryDeletes.begin(), localDirectoryDeletes.end(),
              [](const SyncPlanner::Change &a, const SyncPlanner::Change &b) {
        return a.path.count(QLatin1Char('/')) > b.path.count(QLatin1Char('/'));
    });
    m_sharedLocalDirectoryDeleteQueue.clear();
    for (const SyncPlanner::Change &change : localDirectoryDeletes)
        m_sharedLocalDirectoryDeleteQueue.enqueue(change);
    applyNextSharedRemoteDirectory();
}

void NextcloudClient::applyNextSharedRemoteDirectory()
{
    if (!m_sharedApplyPending)
        return;
    if (m_sharedRemoteDirectoryQueue.isEmpty()) {
        applyNextSharedUpload();
        return;
    }
    const SyncPlanner::Change change = m_sharedRemoteDirectoryQueue.dequeue();
    QString failure;
    if (!SharedSnapshot::containsDirectory(m_sharedRoot, change.path, &failure)) {
        finishSharedApply(false, failure);
        return;
    }
    const QUrl url = remoteUrl(change.path, true);
    if (!isTrustedUrl(url)) {
        finishSharedApply(false, tr("Refusing to send credentials outside the configured HTTPS server."));
        return;
    }
    QNetworkRequest request(url);
    request.setRawHeader("Authorization", m_authorizationHeader);
    request.setRawHeader("If-None-Match", "*");
    request.setAttribute(QNetworkRequest::FollowRedirectsAttribute, false);
    QNetworkReply *reply = m_network->sendCustomRequest(request, "MKCOL");
    m_replies.append(reply);
    const quint64 requestId = m_requestId;
    connect(reply, &QNetworkReply::finished, this, [this, reply, requestId, change]() {
        m_replies.removeAll(reply);
        if (requestId != m_requestId || !m_sharedApplyPending) {
            reply->deleteLater();
            return;
        }
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const bool ok = reply->error() == QNetworkReply::NoError && status == 201;
        reply->deleteLater();
        if (!ok) {
            finishSharedApply(false, tr("Could not create the remote folder (HTTP %1).").arg(status));
            return;
        }
        QString error;
        if (!SharedSnapshot::containsDirectory(m_sharedRoot, change.path, &error)) {
            finishSharedApply(false, error);
            return;
        }
        m_sharedBase.directories.insert(change.path);
        if (!SharedState::save(QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                               m_accountId, m_sharedBase, &error)) {
            finishSharedApply(false, error);
            return;
        }
        QTimer::singleShot(0, this, &NextcloudClient::applyNextSharedRemoteDirectory);
    });
}

void NextcloudClient::applyNextSharedUpload()
{
    if (!m_sharedApplyPending)
        return;
    if (m_sharedUploadQueue.isEmpty()) {
        if (m_sharedUploadingConflictCopies) {
            m_sharedUploadingConflictCopies = false;
            applyNextSharedLocalDelete();
        } else {
            applyNextSharedDelete();
        }
        return;
    }
    const SyncPlanner::Change change = m_sharedUploadQueue.dequeue();
    QString failure;
    const QSharedPointer<QTemporaryFile> snapshot(
        new QTemporaryFile(QDir(m_cacheRoot).filePath(QStringLiteral("shared-upload-XXXXXX"))));
    if (!snapshot->open()
        || !SharedSnapshot::copyVerifiedFile(m_sharedRoot, change.path, change.expectedHash,
                                             snapshot.data(), &failure)
        || !snapshot->flush() || !snapshot->seek(0)) {
        if (failure.isEmpty())
            failure = tr("Could not prepare the local file for upload.");
        finishSharedApply(false, failure);
        return;
    }
    const QUrl url = remoteUrl(change.path, false);
    if (!isTrustedUrl(url)) {
        finishSharedApply(false, tr("Refusing to send credentials outside the configured HTTPS server."));
        return;
    }
    QNetworkRequest request(url);
    request.setRawHeader("Authorization", m_authorizationHeader);
    request.setAttribute(QNetworkRequest::FollowRedirectsAttribute, false);
    if (change.expectedEtag.isEmpty()) {
        request.setRawHeader("If-None-Match", "*");
    } else {
        if (!SyncPlanner::hasStrongEtag(change.expectedEtag)) {
            finishSharedApply(false, tr("The server file cannot be verified safely."));
            return;
        }
        request.setRawHeader("If-Match", change.expectedEtag);
    }
    QNetworkReply *reply = m_network->put(request, snapshot.data());
    m_replies.append(reply);
    const quint64 requestId = m_requestId;
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, snapshot, requestId, change]() {
        m_replies.removeAll(reply);
        if (requestId != m_requestId || !m_sharedApplyPending) {
            reply->deleteLater();
            return;
        }
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray etag = reply->rawHeader("ETag");
        const bool ok = reply->error() == QNetworkReply::NoError
            && (status == 200 || status == 201 || status == 204);
        reply->deleteLater();
        if (!ok) {
            finishSharedApply(false, tr("Could not upload the file (HTTP %1).").arg(status));
            return;
        }
        if (!SyncPlanner::hasStrongEtag(etag)) {
            finishSharedApply(false, tr("The upload completed, but the server did not return a usable version. Review the file again."));
            return;
        }
        SyncPlanner::Baseline baseline;
        baseline.materialized = true;
        baseline.etag = etag;
        baseline.hash = change.expectedHash;
        if (change.expectedEtag.isEmpty() && m_independentCopyMaterializations.contains(change.path)) {
            QString error;
            if (!finishIndependentCopyMaterialization(change.path, &error, etag, change.expectedHash)) {
                finishSharedApply(false, error);
                return;
            }
        }
        m_sharedBase.files.insert(change.path, baseline);
        QString error;
        if (!SharedState::save(QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                               m_accountId, m_sharedBase, &error)) {
            finishSharedApply(false, error);
            return;
        }
        QTimer::singleShot(0, this, &NextcloudClient::applyNextSharedUpload);
    });
}

void NextcloudClient::applyNextSharedDelete()
{
    if (!m_sharedApplyPending)
        return;
    if (m_sharedDeleteQueue.isEmpty()) {
        applyNextSharedRemoteDirectoryDelete();
        return;
    }
    const SyncPlanner::Change change = m_sharedDeleteQueue.dequeue();
    QString failure;
    if (!SyncPlanner::hasStrongEtag(change.expectedEtag)
        || !SharedSnapshot::isFileAbsent(m_sharedRoot, change.path, &failure)) {
        if (failure.isEmpty())
            failure = tr("The server file cannot be verified safely.");
        finishSharedApply(false, failure);
        return;
    }
    const QUrl url = remoteUrl(change.path, false);
    if (!isTrustedUrl(url)) {
        finishSharedApply(false, tr("Refusing to send credentials outside the configured HTTPS server."));
        return;
    }
    QNetworkRequest request(url);
    request.setRawHeader("Authorization", m_authorizationHeader);
    request.setRawHeader("If-Match", change.expectedEtag);
    request.setAttribute(QNetworkRequest::FollowRedirectsAttribute, false);
    QNetworkReply *reply = m_network->sendCustomRequest(request, "DELETE");
    m_replies.append(reply);
    const quint64 requestId = m_requestId;
    connect(reply, &QNetworkReply::finished, this, [this, reply, requestId, change]() {
        m_replies.removeAll(reply);
        if (requestId != m_requestId || !m_sharedApplyPending) {
            reply->deleteLater();
            return;
        }
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const bool ok = reply->error() == QNetworkReply::NoError
            && (status == 200 || status == 204);
        reply->deleteLater();
        if (!ok) {
            finishSharedApply(false, tr("Could not delete the server file (HTTP %1).").arg(status));
            return;
        }
        noteDeletedRemoteChild(change.path);
        m_sharedBase.files.remove(change.path);
        QString error;
        if (!SharedState::save(QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                               m_accountId, m_sharedBase, &error)) {
            finishSharedApply(false, error);
            return;
        }
        QTimer::singleShot(0, this, &NextcloudClient::applyNextSharedDelete);
    });
}

void NextcloudClient::noteDeletedRemoteChild(const QString &path)
{
    QString parent = parentPath(path);
    while (!parent.isEmpty()) {
        m_sharedDirectoriesChangedByDeletion.insert(parent);
        parent = parentPath(parent);
    }
}

void NextcloudClient::applyNextSharedRemoteDirectoryDelete()
{
    if (!m_sharedApplyPending)
        return;
    if (m_sharedRemoteDirectoryDeleteQueue.isEmpty()) {
        applyNextSharedDownload();
        return;
    }
    const SyncPlanner::Change change = m_sharedRemoteDirectoryDeleteQueue.dequeue();
    QString failure;
    if (!SharedSnapshot::isFileAbsent(m_sharedRoot, change.path, &failure)) {
        finishSharedApply(false, failure);
        return;
    }
    const QUrl url = remoteUrl(change.path, true);
    if (!isTrustedUrl(url)) {
        finishSharedApply(false, tr("Refusing to send credentials outside the configured HTTPS server."));
        return;
    }
    sendRequest(url, "PROPFIND", kListingBody, "1",
                [this, change, url](QNetworkReply *reply) {
        if (!m_sharedApplyPending)
            return;
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QVariantList entries;
        QByteArray etag;
        QString error;
        if (reply->error() != QNetworkReply::NoError || (status != 200 && status != 207)
            || !parseFiles(reply->readAll(), change.path, &entries, &error, true, &etag)
            || !entries.isEmpty()
            || !SyncPlanner::hasStrongEtag(change.expectedEtag)
            || !SyncPlanner::hasStrongEtag(etag)
            || (etag != change.expectedEtag
                && !m_sharedDirectoriesChangedByDeletion.contains(change.path))
            || !SharedSnapshot::isFileAbsent(m_sharedRoot, change.path, &error)) {
            if (error.isEmpty())
                error = tr("The server folder is not empty or could not be verified. Review the changes again.");
            finishSharedApply(false, error);
            return;
        }
        QNetworkRequest request(url);
        request.setRawHeader("Authorization", m_authorizationHeader);
        // SabreDAV only compares concrete If-Match ETags for files, not collections.
        request.setRawHeader("If-Match", "*");
        request.setAttribute(QNetworkRequest::FollowRedirectsAttribute, false);
        QNetworkReply *deletion = m_network->sendCustomRequest(request, "DELETE");
        m_replies.append(deletion);
        const quint64 requestId = m_requestId;
        connect(deletion, &QNetworkReply::finished, this, [this, deletion, requestId, change]() {
            m_replies.removeAll(deletion);
            if (requestId != m_requestId || !m_sharedApplyPending) {
                deletion->deleteLater();
                return;
            }
            const int status = deletion->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const bool ok = deletion->error() == QNetworkReply::NoError
                && (status == 200 || status == 204);
            deletion->deleteLater();
            if (!ok) {
                finishSharedApply(false, tr("Could not delete the server folder (HTTP %1).").arg(status));
                return;
            }
            noteDeletedRemoteChild(change.path);
            m_sharedBase.directories.remove(change.path);
            QString error;
            if (!SharedState::save(QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                   m_accountId, m_sharedBase, &error)) {
                finishSharedApply(false, error);
                return;
            }
            QTimer::singleShot(0, this, &NextcloudClient::applyNextSharedRemoteDirectoryDelete);
        });
    });
}

bool NextcloudClient::recoverSharedRemoval(QString *failure)
{
    const QString journalPath = QDir(m_cacheRoot).filePath(QStringLiteral("shared-removal.json"));
    SharedState::PendingRemoval pending;
    const SharedState::LoadResult loaded = SharedState::loadPendingRemoval(
        journalPath, m_accountId, &pending, failure);
    if (loaded == SharedState::NotFound)
        return true;
    if (loaded != SharedState::Loaded)
        return false;

    const QString recovery = QDir(m_cacheRoot).filePath(QStringLiteral("shared-recovery"));
    const QFileInfo recoveryInfo(recovery);
    const QFileInfo privateBackup(QDir(recovery).filePath(pending.backupName));
    QString sharedRecovery;
    if (!SharedSnapshot::sharedRecoveryDirectory(m_sharedRoot, false, &sharedRecovery, failure))
        return false;
    const QFileInfo sharedBackup(sharedRecovery.isEmpty() ? QString()
        : QDir(sharedRecovery).filePath(pending.backupName));
    if (recoveryInfo.isSymLink() || !recoveryInfo.isDir()
        || privateBackup.isSymLink() || sharedBackup.isSymLink()
        || (privateBackup.exists() && sharedBackup.exists())) {
        *failure = tr("The recovery folder is missing or unsafe.");
        return false;
    }
    const QString backupDirectory = sharedBackup.exists() ? sharedRecovery : recovery;
    const bool backupExists = privateBackup.exists() || sharedBackup.exists();
    const bool hasBase = m_sharedBase.files.contains(pending.path);
    const SyncPlanner::Baseline current = m_sharedBase.files.value(pending.path);
    const bool oldBase = pending.hadBaseline
        ? hasBase && current.materialized == pending.baseline.materialized
            && current.etag == pending.baseline.etag && current.hash == pending.baseline.hash
        : !hasBase;
    const bool newBase = hasBase && !pending.stagedName.isEmpty() && current.materialized
        && current.etag == pending.newEtag && current.hash == pending.newHash;
    if (hasBase && !oldBase && !newBase) {
        *failure = tr("The recovery record does not match the saved sync state.");
        return false;
    }
    const QByteArray sourceHash = pending.sourceHash.isEmpty()
        ? pending.baseline.hash : pending.sourceHash;
    const QString source = pending.path
        + (pending.baseline.materialized || !pending.sourceHash.isEmpty()
               ? QString() : QStringLiteral(".aurooo"));
    if (backupExists) {
        if (!SharedSnapshot::copyVerifiedFile(backupDirectory, pending.backupName,
                                              sourceHash, nullptr, failure))
            return false;
        if (!pending.stagedName.isEmpty()) {
            QString absentError;
            if (SharedSnapshot::isFileAbsent(m_sharedRoot, pending.path, &absentError)) {
                if (!oldBase) {
                    *failure = tr("The interrupted download needs manual review.");
                    return false;
                }
                if (!SharedSnapshot::linkVerifiedFile(recovery, pending.stagedName,
                                                       m_sharedRoot, pending.path,
                                                       pending.newHash, failure))
                    return false;
            } else if (!SharedSnapshot::copyVerifiedFile(m_sharedRoot, pending.path,
                                                          pending.newHash, nullptr, failure)
                       || !SharedSnapshot::isFileAbsent(m_sharedRoot,
                                pending.path + QStringLiteral(".aurooo"), failure)) {
                return false;
            }
            if (!oldBase && !newBase) {
                *failure = tr("The interrupted download needs manual review.");
                return false;
            }
            SyncPlanner::Baseline replacement;
            replacement.materialized = true;
            replacement.etag = pending.newEtag;
            replacement.hash = pending.newHash;
            m_sharedBase.files.insert(pending.path, replacement);
            if (!SharedState::save(QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                   m_accountId, m_sharedBase, failure))
                return false;
        } else if (!SharedSnapshot::isFileAbsent(m_sharedRoot, pending.path, failure)) {
            return false;
        } else if (hasBase) {
            m_sharedBase.files.remove(pending.path);
            if (!SharedState::save(QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                                   m_accountId, m_sharedBase, failure))
                return false;
        }
    } else if (!oldBase || !SharedSnapshot::copyVerifiedFile(
                   m_sharedRoot, source, sourceHash, nullptr, failure)) {
        if (failure->isEmpty())
            *failure = tr("The interrupted removal needs manual review.");
        return false;
    }
    if (!QFile::remove(journalPath)) {
        *failure = tr("Could not clear the recovery record.");
        return false;
    }
    if (!pending.stagedName.isEmpty()
        && QFileInfo::exists(QDir(recovery).filePath(pending.stagedName))
        && !QFile::remove(QDir(recovery).filePath(pending.stagedName))) {
        *failure = tr("Could not remove the temporary recovery file.");
        return false;
    }
    return true;
}

bool NextcloudClient::prepareSharedRecovery(QString *recovery, QString *failure)
{
    *recovery = QDir(m_cacheRoot).filePath(QStringLiteral("shared-recovery"));
    const QFileInfo info(*recovery);
    if (info.isSymLink() || (!info.exists() && !QDir().mkpath(*recovery))
        || !QFileInfo(*recovery).isDir()) {
        *failure = tr("Could not create the recovery folder.");
        return false;
    }
    const int directory = ::open(QFile::encodeName(m_cacheRoot).constData(),
                                 O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    const bool durable = directory >= 0 && ::fsync(directory) == 0;
    if (directory >= 0)
        ::close(directory);
    if (!durable) {
        *failure = tr("Could not safely persist the recovery folder.");
        return false;
    }
    return true;
}

void NextcloudClient::applyNextSharedDownload()
{
    if (!m_sharedApplyPending)
        return;
    if (m_sharedDownloadQueue.isEmpty()) {
        if (m_placeholderOpening)
            finishSharedApply(true);
        else if (!m_sharedUploadQueue.isEmpty()) {
            m_sharedUploadingConflictCopies = true;
            applyNextSharedUpload();
        } else
            applyNextSharedLocalDelete();
        return;
    }
    const SyncPlanner::Change change = m_sharedDownloadQueue.dequeue();
    const bool hadBaseline = m_sharedBase.files.contains(change.path);
    SyncPlanner::Baseline baseline = m_sharedBase.files.value(change.path);
    if (!hadBaseline && change.action == SyncPlanner::PreserveBothAfterConflict) {
        baseline.materialized = true;
        baseline.etag = change.expectedEtag;
        baseline.hash = change.expectedHash;
    }
    if ((!hadBaseline && change.action != SyncPlanner::PreserveBothAfterConflict)
        || (change.action != SyncPlanner::PreserveBothAfterConflict
            && baseline.hash != change.expectedHash)
        || !SyncPlanner::hasStrongEtag(baseline.etag)
        || !SyncPlanner::hasStrongEtag(change.expectedEtag)) {
        finishSharedApply(false, tr("The file versions cannot be verified safely."));
        return;
    }
    QString recovery;
    QString failure;
    if (!prepareSharedRecovery(&recovery, &failure)) {
        finishSharedApply(false, failure);
        return;
    }
    const QString stagedName = QUuid::createUuid().toString();
    const QString stagedPath = QDir(recovery).filePath(stagedName);
    downloadFile(change.path, QFileInfo(change.path).fileName(), stagedPath, QByteArray(),
                 [this, change, baseline, hadBaseline, recovery, stagedName, stagedPath]
                 (bool success, const QString &error, bool, const QByteArray &etag, bool) {
        if (!m_sharedApplyPending)
            return;
        if (!success || etag != change.expectedEtag) {
            if (QFileInfo::exists(stagedPath) && !QFile::remove(stagedPath)) {
                finishSharedApply(false, tr("Could not remove the temporary recovery file."));
                return;
            }
            finishSharedApply(false, success ? tr("The server file changed during download.") : error);
            return;
        }
        QFile staged(stagedPath);
        const QString hash = fileHash(stagedPath);
        const int directory = ::open(QFile::encodeName(recovery).constData(),
                                     O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        const bool durable = staged.open(QIODevice::ReadOnly) && !hash.isEmpty()
            && ::fsync(staged.handle()) == 0 && directory >= 0 && ::fsync(directory) == 0;
        if (directory >= 0)
            ::close(directory);
        staged.close();
        if (!durable) {
            finishSharedApply(false, tr("Could not safely persist the downloaded file."));
            return;
        }
        if (change.action == SyncPlanner::PreserveBothAfterConflict) {
            QString placeholderError;
            if (!SharedSnapshot::isFileAbsent(m_sharedRoot,
                                               change.path + QStringLiteral(".aurooo"),
                                               &placeholderError)) {
                finishSharedApply(false, placeholderError);
                return;
            }
            const QString suffix = QFileInfo(change.path).suffix();
            const QString copyPath = change.path + QStringLiteral(".conflict-")
                + QString::fromLatin1(change.expectedHash.left(12))
                + (suffix.isEmpty() ? QString() : QStringLiteral(".") + suffix);
            QTemporaryFile snapshot(QDir(m_cacheRoot).filePath(QStringLiteral("conflict-XXXXXX")));
            QString copyFailure;
            if (!snapshot.open()
                || !SharedSnapshot::copyVerifiedFile(m_sharedRoot, change.path,
                                                       change.expectedHash, &snapshot, &copyFailure)
                || !snapshot.flush() || ::fsync(snapshot.handle()) != 0) {
                if (copyFailure.isEmpty())
                    copyFailure = tr("Could not preserve the changed local file.");
                finishSharedApply(false, copyFailure);
                return;
            }
            if (SharedSnapshot::isFileAbsent(m_sharedRoot, copyPath, &copyFailure)) {
                if (!SharedSnapshot::linkVerifiedFile(m_cacheRoot,
                        QFileInfo(snapshot.fileName()).fileName(), m_sharedRoot, copyPath,
                        change.expectedHash, &copyFailure)) {
                    finishSharedApply(false, copyFailure);
                    return;
                }
            } else if (!SharedSnapshot::copyVerifiedFile(m_sharedRoot, copyPath,
                                                           change.expectedHash, nullptr, &copyFailure)) {
                finishSharedApply(false, tr("The conflict copy already exists or is unsafe: %1")
                                        .arg(copyPath));
                return;
            }
        }
        const QString journal = QDir(m_cacheRoot).filePath(QStringLiteral("shared-removal.json"));
        if (QFileInfo(journal).exists() || QFileInfo(journal).isSymLink()) {
            finishSharedApply(false, tr("An earlier removal needs recovery first."));
            return;
        }
        SharedState::PendingRemoval pending;
        pending.path = change.path;
        pending.baseline = baseline;
        pending.hadBaseline = hadBaseline;
        if (change.action == SyncPlanner::PreserveBothAfterConflict)
            pending.sourceHash = change.expectedHash;
        pending.backupName = QUuid::createUuid().toString();
        pending.stagedName = stagedName;
        pending.newEtag = change.expectedEtag;
        pending.newHash = hash.toLatin1();
        QString failure;
        const QString source = change.path
            + (baseline.materialized || !pending.sourceHash.isEmpty()
                   ? QString() : QStringLiteral(".aurooo"));
        if (!SharedState::savePendingRemoval(journal, m_accountId, pending, &failure)
            || !SharedSnapshot::quarantineFile(m_sharedRoot, source,
                                                pending.sourceHash.isEmpty()
                                                    ? baseline.hash : pending.sourceHash,
                                                recovery, pending.backupName, &failure)
            || !recoverSharedRemoval(&failure)) {
            finishSharedApply(false, failure);
            return;
        }
        if (!finishIndependentCopyMaterialization(change.path, &failure)) {
            finishSharedApply(false, failure);
            return;
        }
        if (change.action == SyncPlanner::PreserveBothAfterConflict) {
            const QString suffix = QFileInfo(change.path).suffix();
            const QString copyPath = change.path + QStringLiteral(".conflict-")
                + QString::fromLatin1(change.expectedHash.left(12))
                + (suffix.isEmpty() ? QString() : QStringLiteral(".") + suffix);
            m_sharedUploadQueue.enqueue(SyncPlanner::Change{
                copyPath, SyncPlanner::Upload, QByteArray(), change.expectedHash});
        }
        if (m_placeholderOpening && change.path == m_placeholderSelected
            && !openLocalFile(QDir(m_sharedRoot).filePath(change.path))) {
            finishSharedApply(false, errorMessage());
            return;
        }
        QTimer::singleShot(0, this, &NextcloudClient::applyNextSharedDownload);
    }, change.expectedEtag,
       m_placeholderOpening && change.path != m_placeholderSelected ? 5LL * 1024 * 1024 : -1);
}

void NextcloudClient::applyNextSharedLocalDelete()
{
    if (!m_sharedApplyPending)
        return;
    if (m_sharedLocalDeleteQueue.isEmpty()) {
        applyNextSharedLocalDirectoryDelete();
        return;
    }
    const SyncPlanner::Change change = m_sharedLocalDeleteQueue.dequeue();
    verifySharedDeletion(change, [this, change]() { applySharedLocalDelete(change); });
}

void NextcloudClient::applySharedLocalDelete(const SyncPlanner::Change &change)
{
    const SyncPlanner::Baseline baseline = m_sharedBase.files.value(change.path);
    if (!m_sharedBase.files.contains(change.path)
        || baseline.hash != change.expectedHash
        || !SyncPlanner::hasStrongEtag(baseline.etag)) {
        finishSharedApply(false, tr("The local file cannot be verified safely."));
        return;
    }
    QString recovery;
    QString failure;
    if (!prepareSharedRecovery(&recovery, &failure)) {
        finishSharedApply(false, failure);
        return;
    }
    const QString journalPath = QDir(m_cacheRoot).filePath(QStringLiteral("shared-removal.json"));
    if (QFileInfo(journalPath).exists() || QFileInfo(journalPath).isSymLink()) {
        finishSharedApply(false, tr("An earlier removal needs recovery first."));
        return;
    }
    SharedState::PendingRemoval pending;
    pending.path = change.path;
    pending.baseline = baseline;
    pending.backupName = QUuid::createUuid().toString();
    if (!SharedState::savePendingRemoval(journalPath, m_accountId, pending, &failure)) {
        finishSharedApply(false, failure);
        return;
    }
    const QString source = change.path
        + (baseline.materialized ? QString() : QStringLiteral(".aurooo"));
    if (!SharedSnapshot::quarantineFile(m_sharedRoot, source, baseline.hash,
                                        recovery, pending.backupName, &failure)
        || !recoverSharedRemoval(&failure)) {
        finishSharedApply(false, failure);
        return;
    }
    QTimer::singleShot(0, this, &NextcloudClient::applyNextSharedLocalDelete);
}

void NextcloudClient::applyNextSharedLocalDirectoryDelete()
{
    if (!m_sharedApplyPending)
        return;
    if (m_sharedLocalDirectoryDeleteQueue.isEmpty()) {
        finishSharedApply(true);
        return;
    }
    const SyncPlanner::Change change = m_sharedLocalDirectoryDeleteQueue.dequeue();
    verifySharedDeletion(change, [this, change]() { applySharedLocalDirectoryDelete(change); });
}

void NextcloudClient::applySharedLocalDirectoryDelete(const SyncPlanner::Change &change)
{
    QString failure;
    const bool removed = change.action == SyncPlanner::DeleteLocalDirectory
        ? SharedSnapshot::removeEmptyDirectory(m_sharedRoot, change.path, &failure)
        : SharedSnapshot::isFileAbsent(m_sharedRoot, change.path, &failure);
    if (!removed) {
        finishSharedApply(false, failure);
        return;
    }
    m_sharedBase.directories.remove(change.path);
    if (!SharedState::save(QDir(m_cacheRoot).filePath(QStringLiteral("shared-state.json")),
                           m_accountId, m_sharedBase, &failure)) {
        finishSharedApply(false, failure);
        return;
    }
    QTimer::singleShot(0, this, &NextcloudClient::applyNextSharedLocalDirectoryDelete);
}

void NextcloudClient::finishSharedApply(bool success, const QString &failure)
{
    m_independentBranchQueue.clear();
    m_independentBranchesPrepared = false;
    const bool openingPlaceholder = m_placeholderOpening;
    const bool automatic = m_sharedAutoApply;
    const QVector<SyncPlanner::Change> deferred = m_sharedDeferredPlan;
    const QString openAfterReview = m_openAfterReviewPath;
    m_openAfterReviewPath.clear();
    m_placeholderOpening = false;
    m_placeholderSelected.clear();
    m_sharedApplyPending = false;
    m_sharedAutoApply = false;
    m_sharedDeferredPlan.clear();
    m_sharedApplyLock.reset();
    m_sharedRemoteDirectoryQueue.clear();
    m_sharedUploadQueue.clear();
    m_sharedUploadingConflictCopies = false;
    m_sharedDeleteQueue.clear();
    m_sharedRemoteDirectoryDeleteQueue.clear();
    m_sharedDirectoriesChangedByDeletion.clear();
    m_sharedDownloadQueue.clear();
    m_sharedLocalDeleteQueue.clear();
    m_sharedLocalDirectoryDeleteQueue.clear();
    m_sharedDeletionValidationQueue.clear();
    m_sharedReviewFingerprint.clear();
    m_sharedPlan.clear();
    m_sharedChanges.clear();
    setSyncing(false);
    if (automatic && success && !deferred.isEmpty()) {
        m_sharedPlan = deferred;
        for (const SyncPlanner::Change &change : deferred) {
            QVariantMap item{
                {QStringLiteral("path"), change.path},
                {QStringLiteral("action"), sharedActionName(change.action)}};
            if (change.action == SyncPlanner::Conflict
                && sharedTypeConflictRequiresRecovery(change.path))
                item.insert(QStringLiteral("replaceLocalFolder"), true);
            if (change.action == SyncPlanner::Conflict
                && m_independentCopyMaterializations.contains(change.path)
                && !m_sharedRemoteFiles.contains(change.path))
                item.insert(QStringLiteral("restoreMissingOpenedFile"), true);
            if (change.action == SyncPlanner::Conflict && m_independentCopyConflicts.contains(change.path))
                item.insert(QStringLiteral("copyLocations"), m_independentCopyLocations.value(change.path));
            m_sharedChanges.append(item);
        }
        m_sharedReviewFingerprint = sharedSnapshotFingerprint();
    }
    if (automatic && m_isBackgroundSync) {
        if (!success)
            setErrorMessage(tr("Shared sync stopped: %1").arg(failure));
        else if (deferred.isEmpty())
            finishPinReconciliation();
        emit sharedScanChanged();
        finishBackgroundSharedScan(success, failure);
        return;
    }
    if (success)
        emit listingRefreshRequested();
    if (automatic && success && !deferred.isEmpty()) {
        setSyncStatus(tr("Some changes require review."));
        emit sharedScanChanged();
        emit sharedReviewReady();
        return;
    }
    if (openingPlaceholder) {
        if (!success)
            setErrorMessage(tr("Could not open or download the placeholder: %1").arg(failure));
        emit sharedScanChanged();
        return;
    }
    if (!success) {
        setErrorMessage(tr("Shared sync stopped: %1").arg(failure));
    } else {
        setErrorMessage(QString());
        finishPinReconciliation();
        QSettings settings;
        const QString now = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
        settings.setValue(accountSetting(QStringLiteral("shared/lastApplied")), now);
        settings.remove(accountSetting(QStringLiteral("shared/lastChecked")));
        settings.remove(accountSetting(QStringLiteral("shared/detectedChanges")));
        settings.remove(accountSetting(QStringLiteral("shared/checkError")));
        settings.sync();
        if (settings.status() != QSettings::NoError)
            setErrorMessage(tr("Changes were applied, but sync status could not be saved."));
        setSyncStatus(automatic
            ? tr("Changes were synchronized.")
            : tr("Reviewed changes were applied. Check again for newer changes."), false);
        emit sharedSyncApplied();
        if (!openAfterReview.isEmpty()) {
            const QString account = m_accountId;
            QTimer::singleShot(0, this, [this, openAfterReview, account]() {
                if (!m_authenticated || m_accountId != account)
                    return;
                bool found = false;
                if (openAvailableSharedFile(openAfterReview, &found) && !found)
                    setErrorMessage(tr("The file is no longer available. Review the changes again."));
            });
        }
    }
    emit sharedScanChanged();
}

void NextcloudClient::syncNow()
{
    if (!requireOnline())
        return;
    if (m_delegatedBackgroundSync && (m_sharedScanBusy || m_sharedApplyPending)) {
        m_backgroundSyncDeadline.stop();
        m_delegatedBackgroundSync = false;
        m_isBackgroundSync = false;
        if (m_syncBridgePeer) {
            m_syncBridgePeer->write("error\n");
            m_syncBridgePeer->disconnectFromServer();
            m_syncBridgePeer.clear();
        }
        setErrorMessage(QString());
        setSyncStatus(tr("Continuing synchronization in the app."));
        return;
    }
    if (m_sharedScanBusy || m_sharedApplyPending || m_syncing || m_backgroundSyncing) {
        setErrorMessage(QString());
        setSyncStatus(tr("Sync is already running."));
        return;
    }
    if (!m_authenticated) {
        setSyncStatus(tr("Sign in to sync offline files."));
        return;
    }
    if (!m_persistentFeaturesAvailable) {
        setSyncStatus(tr("Offline pinning and sync are disabled in this session."));
        return;
    }
    previewSharedSync();
}

void NextcloudClient::checkConnection()
{
    if (!onlineReady() || m_authorizationHeader.isEmpty()
        || m_collectionUrl.isEmpty() || m_connectionProbeInFlight
        || !isTrustedUrl(m_collectionUrl)) {
        return;
    }

    m_connectionProbeInFlight = true;
    setServerConnected(false);
    sendRequest(m_collectionUrl, "PROPFIND", kListingBody, "0",
                [this](QNetworkReply *) {
        m_connectionProbeInFlight = false;
    });
}

void NextcloudClient::refreshQuota()
{
    if (!onlineReady() || m_authorizationHeader.isEmpty())
        return;
    if (m_quotaRequestInFlight) {
        m_quotaRefreshPending = true;
        return;
    }

    const QString davSuffix = QStringLiteral("remote.php/dav/");
    QString basePath = m_davUrl.path();
    const QString encodedCollection = m_collectionUrl.path(QUrl::FullyEncoded);
    const int userStart = encodedCollection.lastIndexOf(QStringLiteral("/files/"));
    QString user = userStart < 0 ? QString()
        : encodedCollection.mid(userStart + QStringLiteral("/files/").size());
    if (user.endsWith(QLatin1Char('/')))
        user.chop(1);
    user = QUrl::fromPercentEncoding(user.toUtf8());
    if (!basePath.endsWith(davSuffix) || !safeRemoteName(user)) {
        qWarning("Could not refresh storage quota: invalid account path.");
        return;
    }
    basePath.chop(davSuffix.size());
    QUrl url(m_davUrl);
    url.setPath(basePath + QStringLiteral("ocs/v1.php/cloud/users/") + user);
    if (!isTrustedUrl(url)) {
        qWarning("Could not refresh storage quota: untrusted account URL.");
        return;
    }
    QNetworkRequest request(url);
    request.setRawHeader("Authorization", m_authorizationHeader);
    request.setRawHeader("OCS-APIRequest", "true");
    request.setRawHeader("Accept", "application/json");
    request.setAttribute(QNetworkRequest::FollowRedirectsAttribute, false);
    m_quotaRequestInFlight = true;
    QNetworkReply *reply = m_network->get(request);
    m_replies.append(reply);
    const quint64 requestId = m_requestId;
    connect(reply, &QNetworkReply::finished, this, [this, reply, requestId]() {
        m_replies.removeAll(reply);
        if (requestId == m_requestId) {
            QVariantMap quota;
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (reply->error() == QNetworkReply::NoError && status >= 200 && status < 300) {
                const QJsonObject ocs = QJsonDocument::fromJson(reply->readAll())
                                            .object().value(QStringLiteral("ocs")).toObject();
                const QJsonObject meta = ocs.value(QStringLiteral("meta")).toObject();
                const QJsonObject data = ocs.value(QStringLiteral("data")).toObject()
                                             .value(QStringLiteral("quota")).toObject();
                bool usedOk = false, freeOk = false, totalOk = false, limitOk = false;
                const qlonglong used = data.value(QStringLiteral("used")).toVariant()
                                           .toLongLong(&usedOk);
                const qlonglong free = data.value(QStringLiteral("free")).toVariant()
                                           .toLongLong(&freeOk);
                const qlonglong total = data.value(QStringLiteral("total")).toVariant()
                                            .toLongLong(&totalOk);
                const QVariant limitValue = data.value(QStringLiteral("quota")).toVariant();
                const qlonglong limit = limitValue.toLongLong(&limitOk);
                const bool unlimited = (limitOk && limit == -3)
                    || limitValue.toString().compare(QStringLiteral("none"),
                                                     Qt::CaseInsensitive) == 0;
                if (meta.value(QStringLiteral("status")).toString() == QStringLiteral("ok")
                    && usedOk && used >= 0
                    && (unlimited || (freeOk && free >= 0 && totalOk && total >= 0))) {
                    quota.insert(QStringLiteral("used"), used);
                    quota.insert(QStringLiteral("unlimited"), unlimited);
                    if (freeOk && free >= 0)
                        quota.insert(QStringLiteral("available"), free);
                    if (!unlimited)
                        quota.insert(QStringLiteral("total"), total);
                }
            }
            if (!quota.isEmpty()) {
                m_storageQuota = quota;
                if (m_persistentFeaturesAvailable && !m_accountId.isEmpty()) {
                    QSettings settings;
                    settings.setValue(accountSetting(QStringLiteral("appBar/storageQuota")), quota);
                    settings.sync();
                    if (settings.status() != QSettings::NoError)
                        qWarning("Could not save the storage quota cache.");
                }
            } else {
                qWarning("Could not refresh storage quota.");
            }
            emit storageQuotaChanged();
            m_quotaRequestInFlight = false;
            if (m_quotaRefreshPending) {
                m_quotaRefreshPending = false;
                refreshQuota();
            }
        }
        reply->deleteLater();
    });
}

void NextcloudClient::runBackgroundSync()
{
    m_isBackgroundSync = true;
    m_tokenLogin = true;
    if (!loadCredentials(tokenDirectory()) || !selectAccount()) {
        qWarning("Nextcloud background sync skipped: saved token is unavailable.");
        emit syncFinished(false);
        return;
    }

    setPersistentFeaturesAvailable(true);
    setAuthenticated(true);
    requestForegroundBackgroundSync();
}

QString NextcloudClient::syncBridgeDirectory() const
{
    return m_syncBridgeDirectoryOverride.isEmpty()
        ? Aurora::Application::filesDir(false).filePath(QStringLiteral("sync-ipc"))
        : m_syncBridgeDirectoryOverride;
}

void NextcloudClient::startForegroundSyncBridge()
{
    const QString directory = syncBridgeDirectory();
    const QByteArray encoded = QFile::encodeName(directory);
    if (!QDir().mkpath(QFileInfo(directory).absolutePath())) {
        qWarning("Cannot access the foreground sync communication parent directory.");
        return;
    }
    if (::mkdir(encoded.constData(), 0700) != 0 && errno != EEXIST) {
        qWarning("Cannot create the foreground sync communication directory.");
        return;
    }
    struct stat info;
    if (::lstat(encoded.constData(), &info) != 0 || !S_ISDIR(info.st_mode)
        || info.st_uid != ::geteuid() || (info.st_mode & 0077) != 0) {
        qWarning("The foreground sync communication directory is not private.");
        return;
    }
    m_syncBridgeLock.reset(new QLockFile(QDir(directory).filePath(QStringLiteral("owner.lock"))));
    if (!m_syncBridgeLock->tryLock()) {
        m_syncBridgeLock.reset();
        qWarning("A foreground sync communication endpoint is already in use.");
        return;
    }
    const QString endpoint = QDir(directory).filePath(QStringLiteral("socket"));
    QLocalServer::removeServer(endpoint);
    m_syncBridgeServer.setSocketOptions(QLocalServer::UserAccessOption);
    if (!m_syncBridgeServer.listen(endpoint)) {
        qWarning("Cannot listen for foreground sync requests.");
        m_syncBridgeLock.reset();
        return;
    }
    connect(&m_syncBridgeServer, &QLocalServer::newConnection, this, [this]() {
        while (QLocalSocket *socket = m_syncBridgeServer.nextPendingConnection()) {
            socket->setParent(this);
            connect(socket, &QLocalSocket::readyRead, this, [this, socket]() {
                if (socket->bytesAvailable() > 128) {
                    socket->disconnectFromServer();
                    return;
                }
                if (!socket->canReadLine())
                    return;
                socket->setProperty("requestHandled", true);
                const QList<QByteArray> request = socket->readLine().trimmed().split(' ');
                bool deadlineOk = false;
                const qint64 deadline = request.size() == 2
                    ? request.at(1).toLongLong(&deadlineOk) : 0;
                const qint64 now = monotonicMilliseconds();
                if (socket->bytesAvailable() || request.size() != 2
                    || request.at(0) != m_accountId.toLatin1() || m_accountId.isEmpty()
                    || !deadlineOk || !QElapsedTimer::isMonotonic()
                    || deadline < now || deadline - now > 3000) {
                    socket->write("reject\n");
                    socket->disconnectFromServer();
                    return;
                }
                disconnect(socket, &QLocalSocket::readyRead, this, nullptr);
                acceptBackgroundSyncRequest(socket, deadline);
            });
            connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
            QTimer::singleShot(3000, socket, [socket]() {
                if (socket->state() == QLocalSocket::ConnectedState
                    && !socket->property("requestHandled").toBool())
                    socket->disconnectFromServer();
            });
        }
    });
}

void NextcloudClient::acceptBackgroundSyncRequest(QLocalSocket *socket, qint64 deadline)
{
    if (!onlineReady() || !m_persistentFeaturesAvailable || !m_localMonitor
        || m_isBackgroundSync || m_busy || m_sharedScanBusy || m_sharedApplyPending || m_syncing
        || m_fileOperationInProgress || m_backgroundSyncing || m_sharedApplyLock) {
        socket->write("reject\n");
        socket->disconnectFromServer();
        return;
    }
    m_sharedApplyLock.reset(new QLockFile(QDir(m_cacheRoot).filePath(QStringLiteral("sync.lock"))));
    if (!m_sharedApplyLock->tryLock()) {
        m_sharedApplyLock.reset();
        socket->write("reject\n");
        socket->disconnectFromServer();
        return;
    }
    if (monotonicMilliseconds() > deadline) {
        m_sharedApplyLock.reset();
        socket->write("reject\n");
        socket->disconnectFromServer();
        return;
    }
    m_syncBridgePeer = socket;
    m_delegatedBackgroundSync = true;
    m_isBackgroundSync = true;
    socket->write("accepted\n");
    socket->flush();
    m_backgroundSyncDeadline.start(backgroundDeadlineSeconds() * 1000);
    previewSharedSync();
    if (!m_sharedScanBusy && m_delegatedBackgroundSync)
        finishBackgroundSharedScan(false, m_errorMessage);
}

void NextcloudClient::requestForegroundBackgroundSync()
{
    if (!QElapsedTimer::isMonotonic()) {
        startLocalBackgroundSync();
        return;
    }
    const QByteArray directory = QFile::encodeName(syncBridgeDirectory());
    struct stat info;
    if (::lstat(directory.constData(), &info) != 0 || !S_ISDIR(info.st_mode)
        || info.st_uid != ::geteuid() || (info.st_mode & 0077) != 0) {
        startLocalBackgroundSync();
        return;
    }
    QLocalSocket *socket = new QLocalSocket(this);
    m_syncBridgeClient = socket;
    m_bridgeRequestSent = false;
    m_bridgeAccepted = false;
    m_bridgeAcceptDeadline = monotonicMilliseconds() + 3000;
    m_bridgeReplyBuffer.clear();
    connect(socket, &QLocalSocket::connected, this, [this, socket]() {
        m_bridgeRequestSent = true;
        socket->write(m_accountId.toLatin1() + ' '
                      + QByteArray::number(m_bridgeAcceptDeadline) + '\n');
        socket->flush();
    });
    connect(socket, &QLocalSocket::readyRead, this, [this, socket]() {
        m_bridgeReplyBuffer += socket->readAll();
        if (m_bridgeReplyBuffer.size() > 128) {
            m_syncBridgeClient.clear();
            socket->abort();
            socket->deleteLater();
            finishBackgroundSharedScan(false, tr("The foreground sync response was invalid."));
            return;
        }
        while (m_bridgeReplyBuffer.contains('\n')) {
            const int end = m_bridgeReplyBuffer.indexOf('\n');
            const QByteArray line = m_bridgeReplyBuffer.left(end);
            m_bridgeReplyBuffer.remove(0, end + 1);
            if (line == "accepted" && !m_bridgeAccepted) {
                m_bridgeAccepted = true;
            } else if (line == "reject" && !m_bridgeAccepted) {
                m_syncBridgeClient.clear();
                socket->abort();
                socket->deleteLater();
                startLocalBackgroundSync();
                return;
            } else if (m_bridgeAccepted && (line == "ok" || line == "error")) {
                m_syncBridgeClient.clear();
                socket->disconnectFromServer();
                socket->deleteLater();
                emit syncFinished(line == "ok");
                return;
            } else {
                m_syncBridgeClient.clear();
                socket->abort();
                socket->deleteLater();
                finishBackgroundSharedScan(false, tr("The foreground sync response was invalid."));
                return;
            }
        }
    });
    connect(socket, &QLocalSocket::disconnected, this, [this, socket]() {
        if (m_syncBridgeClient != socket)
            return;
        m_syncBridgeClient.clear();
        socket->deleteLater();
        if (!m_bridgeRequestSent)
            startLocalBackgroundSync();
        else
            finishBackgroundSharedScan(false, tr("The foreground sync connection was interrupted."));
    });
    connect(socket, static_cast<void (QLocalSocket::*)(QLocalSocket::LocalSocketError)>(
                &QLocalSocket::error), this, [this, socket](QLocalSocket::LocalSocketError) {
        if (m_syncBridgeClient != socket)
            return;
        m_syncBridgeClient.clear();
        socket->deleteLater();
        if (!m_bridgeRequestSent)
            startLocalBackgroundSync();
        else
            finishBackgroundSharedScan(false, tr("The foreground sync connection was interrupted."));
    });
    QTimer::singleShot(4000, socket, [this, socket]() {
        if (m_syncBridgeClient != socket || m_bridgeAccepted)
            return;
        m_syncBridgeClient.clear();
        socket->abort();
        socket->deleteLater();
        if (monotonicMilliseconds() >= m_bridgeAcceptDeadline)
            startLocalBackgroundSync();
        else
            finishBackgroundSharedScan(false, tr("The foreground sync connection timed out."));
    });
    QTimer::singleShot((backgroundDeadlineSeconds() + 10) * 1000, socket, [this, socket]() {
        if (m_syncBridgeClient != socket)
            return;
        m_syncBridgeClient.clear();
        socket->abort();
        socket->deleteLater();
        if (!m_bridgeRequestSent)
            startLocalBackgroundSync();
        else
            finishBackgroundSharedScan(false, tr("The foreground sync connection timed out."));
    });
    socket->connectToServer(QDir(syncBridgeDirectory()).filePath(QStringLiteral("socket")));
}

void NextcloudClient::startLocalBackgroundSync()
{
    m_sharedApplyLock.reset(new QLockFile(QDir(m_cacheRoot).filePath(QStringLiteral("sync.lock"))));
    if (!m_sharedApplyLock->tryLock()) {
        const QLockFile::LockError lockError = m_sharedApplyLock->error();
        m_sharedApplyLock.reset();
        if (lockError == QLockFile::LockFailedError) {
            qInfo("Background sync skipped because another file operation is active.");
            emit syncFinished(false);
        } else {
            finishBackgroundSharedScan(false, tr("The background sync lock could not be checked."));
        }
        return;
    }
    if (!m_delegatedBackgroundSync) {
        QSettings settings;
        settings.setValue(accountSetting(QStringLiteral("offline/syncInProgress")), true);
        settings.sync();
        if (settings.status() != QSettings::NoError) {
            finishBackgroundSharedScan(false, tr("The background sync state could not be saved."));
            return;
        }
        m_backgroundMarkerOwned = true;
    }
    m_backgroundSyncDeadline.start(backgroundDeadlineSeconds() * 1000);
    previewSharedSync();
    if (!m_sharedScanBusy)
        finishBackgroundSharedScan(false, m_errorMessage);
}

void NextcloudClient::finishBackgroundSharedScan(bool success, const QString &failure)
{
    m_backgroundSyncDeadline.stop();
    QSettings settings;
    if (m_backgroundMarkerOwned) {
        settings.remove(accountSetting(QStringLiteral("offline/syncInProgress")));
        settings.remove(accountSetting(QStringLiteral("offline/backgroundProgress")));
        m_backgroundMarkerOwned = false;
    }
    if (success) {
        settings.setValue(accountSetting(QStringLiteral("shared/detectedChanges")),
                          m_sharedChanges.size());
        settings.setValue(accountSetting(QStringLiteral("shared/lastChecked")),
                          QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
        if (m_sharedChanges.isEmpty())
            settings.setValue(accountSetting(QStringLiteral("shared/lastApplied")),
                              QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
        settings.remove(accountSetting(QStringLiteral("shared/checkError")));
    } else {
        settings.setValue(accountSetting(QStringLiteral("shared/checkError")),
                          failure.isEmpty() ? tr("Background check failed.") : failure);
    }
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        qWarning("Could not save the background shared-folder check status.");
        success = false;
    }
    m_sharedApplyLock.reset();
    if (m_delegatedBackgroundSync) {
        if (m_syncBridgePeer) {
            m_syncBridgePeer->write(success ? "ok\n" : "error\n");
            m_syncBridgePeer->disconnectFromServer();
            m_syncBridgePeer.clear();
        }
        m_delegatedBackgroundSync = false;
        m_isBackgroundSync = false;
        readBackgroundSharedStatus();
        emit sharedScanChanged();
    }
    emit syncFinished(success);
}

void NextcloudClient::readBackgroundSharedStatus()
{
    if (m_accountId.isEmpty() || m_isBackgroundSync)
        return;
    QSettings settings;
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        setErrorMessage(tr("The background check status could not be read."));
        return;
    }
    const QString failure = settings.value(accountSetting(
        QStringLiteral("shared/checkError"))).toString();
    if (!failure.isEmpty()) {
        setSyncStatus(tr("Background check failed: %1").arg(failure));
        return;
    }
    if (!settings.contains(accountSetting(QStringLiteral("shared/lastChecked"))))
        return;
    const QString checked = settings.value(
        accountSetting(QStringLiteral("shared/lastChecked"))).toString();
    const int count = settings.value(
        accountSetting(QStringLiteral("shared/detectedChanges"))).toInt();
    setSyncStatus(count > 0
        ? tr("Changes detected: %1. Review them before syncing. Checked: %2.")
              .arg(count).arg(checked)
        : tr("Background synchronization completed. Checked: %1.").arg(checked),
        count > 0);
}

void NextcloudClient::sendRequest(
    const QUrl &url,
    const QByteArray &method,
    const QByteArray &body,
    const QByteArray &depth,
    const std::function<void(QNetworkReply *)> &handler,
    bool allowMissing,
    int timeoutMs)
{
    if (!isTrustedUrl(url)) {
        setErrorMessage(tr("Refusing to send credentials outside the configured HTTPS server."));
        return;
    }

    QNetworkRequest request(url);
    request.setRawHeader("Authorization", m_authorizationHeader);
    request.setAttribute(QNetworkRequest::FollowRedirectsAttribute, false);
    if (!depth.isEmpty())
        request.setRawHeader("Depth", depth);
    request.setHeader(QNetworkRequest::ContentTypeHeader,
                      QStringLiteral("application/xml; charset=utf-8"));

    QNetworkReply *reply = nullptr;
    if (method == "GET") {
        reply = m_network->get(request);
    } else {
        QBuffer *bodyDevice = new QBuffer(this);
        bodyDevice->setData(body);
        bodyDevice->open(QIODevice::ReadOnly);
        reply = m_network->sendCustomRequest(request, method, bodyDevice);
        connect(reply, &QNetworkReply::finished, bodyDevice, &QObject::deleteLater);
    }
    m_replies.append(reply);
    if (timeoutMs > 0 || (m_resuming && m_restoreOffline && m_busy))
        QTimer::singleShot(timeoutMs > 0 ? timeoutMs : 30000, reply, [reply]() {
            if (reply->isRunning())
                reply->abort();
        });
    const quint64 requestId = m_requestId;
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, handler, requestId, allowMissing]() {
        m_replies.removeAll(reply);
        if (requestId != m_requestId) {
            reply->deleteLater();
            return;
        }
        const int status = reply->attribute(
            QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QNetworkReply::NetworkError error = reply->error();
        const bool expectedMissing = allowMissing && (status == 404 || status == 410)
            && (error == QNetworkReply::NoError
                || error == QNetworkReply::ContentNotFoundError
                || error == QNetworkReply::ContentGoneError);
        setServerConnected(expectedMissing || (error == QNetworkReply::NoError
                           && status >= 200 && status < 300));
        handler(reply);
        reply->deleteLater();
    });
}

bool NextcloudClient::openSecureStore(const QString &password, QString *failure)
{
    const auto describeCallFailure = [this](const QString &operation,
                                            const QDBusMessage &reply) {
        if (reply.type() == QDBusMessage::ErrorMessage) {
            return tr("%1 failed (%2: %3).")
                .arg(operation, reply.errorName(), reply.errorMessage());
        }
        return tr("%1 returned an invalid D-Bus response.").arg(operation);
    };

    m_secureStoreAlreadyOpened = false;
    m_secureStorePasswordVerified = false;
    m_secureStoreRoot.clear();
    const QDBusConnection bus = QDBusConnection::systemBus();
    if (!bus.isConnected()) {
        const QDBusError error = bus.lastError();
        *failure = tr("Aurora secure storage could not connect to the system D-Bus "
                      "(%1: %2).").arg(error.name(), error.message());
        return false;
    }

    QDBusConnectionInterface *busInterface = bus.interface();
    if (!busInterface) {
        const QDBusError error = bus.lastError();
        *failure = tr("Aurora secure storage could not inspect the system D-Bus "
                      "(%1: %2).").arg(error.name(), error.message());
        return false;
    }

    const QDBusReply<bool> serviceRegistered =
        busInterface->isServiceRegistered(QString::fromLatin1(kSstoreService));
    if (!serviceRegistered.isValid()) {
        const QDBusError error = serviceRegistered.error();
        *failure = tr("Could not check Aurora secure-storage service registration "
                      "(%1: %2).").arg(error.name(), error.message());
        return false;
    }
    if (!serviceRegistered.value()) {
        *failure = tr("Aurora secure-storage service '%1' is not registered on the "
                      "system D-Bus.").arg(QString::fromLatin1(kSstoreService));
        return false;
    }

    QDBusInterface storage(kSstoreService, kSstoreObjectPath, kSstoreInterface,
                           bus);
    if (!storage.isValid()) {
        const QDBusError error = storage.lastError();
        *failure = tr("Aurora secure-storage D-Bus interface is unavailable "
                      "(%1: %2).").arg(error.name(), error.message());
        return false;
    }

    QDBusMessage existsReply = storage.call(QStringLiteral("Exists"));
    if (existsReply.type() != QDBusMessage::ReplyMessage
        || existsReply.arguments().size() != 1
        || existsReply.arguments().at(0).type() != QVariant::Bool) {
        *failure = describeCallFailure(tr("Checking Aurora secure-storage container"),
                                       existsReply);
        return false;
    }

    if (!existsReply.arguments().at(0).toBool()) {
        const QDBusMessage createReply = storage.call(QStringLiteral("Create"), password);
        if (createReply.type() != QDBusMessage::ReplyMessage
            || createReply.arguments().size() != 1
            || createReply.arguments().at(0).type() != QVariant::Int) {
            *failure = describeCallFailure(tr("Creating Aurora secure-storage container"),
                                           createReply);
            return false;
        }
        const int result = createReply.arguments().at(0).toInt();
        if (result != kSstoreOk) {
            if (result == kSstoreRepeatedPassword) {
                *failure = tr("Aurora secure storage cannot create a container because "
                              "this password was previously used for a container on "
                              "this device (sstore 4). To enable offline features, "
                              "choose a different, previously unused vault password.");
            } else {
                *failure = tr("Aurora secure storage rejected this password or could not "
                              "create its encrypted container (sstore result %1).")
                    .arg(result);
            }
            return false;
        }
    }

    const QDBusMessage openReply = storage.call(QStringLiteral("Open"), password);
    if (openReply.type() != QDBusMessage::ReplyMessage
        || openReply.arguments().size() != 2
        || openReply.arguments().at(0).type() != QVariant::Int
        || openReply.arguments().at(1).type() != QVariant::String) {
        *failure = describeCallFailure(tr("Opening Aurora secure-storage container"),
                                       openReply);
        return false;
    }

    int result = openReply.arguments().at(0).toInt();
    QString path = openReply.arguments().at(1).toString();
    m_secureStoreAlreadyOpened =
        result == kSstoreAlreadyOpened || path == QStringLiteral("Already mounted");
    const QByteArray passwordHash =
        QCryptographicHash::hash(password.toUtf8(), QCryptographicHash::Sha256);
    if (m_secureStoreAlreadyOpened) {
        if (!m_secureStorePasswordHash.isEmpty()) {
            if (m_secureStorePasswordHash != passwordHash) {
                *failure = tr("Aurora secure storage is already open with a different "
                              "vault password. Credentials were not changed.");
                return false;
            }
            m_secureStorePasswordVerified = true;
        }
        path = m_secureStoreRoot.isEmpty() ? secureStorePath() : m_secureStoreRoot;
    }
    if ((result != kSstoreOk && result != kSstoreAlreadyOpened)
        || path.isEmpty() || !QFileInfo(path).isDir()) {
        if (result == kSstoreIncorrectPassword) {
            *failure = tr("The vault password did not unlock Aurora secure storage. "
                          "Credentials were not saved.");
        } else if (result == kSstoreExpiredPassword) {
            *failure = tr("Aurora secure-storage password has expired. Use the supported "
                          "secure-storage password change process before signing in.");
        } else if (result == kSstoreEmptyContainer
                   || path == QStringLiteral("Container empty")) {
            *failure = tr("Aurora secure storage reported an empty container. "
                          "Credentials were not saved.");
        } else {
            *failure = tr("Aurora secure storage could not be unlocked with this vault password. "
                          "Background sync is disabled.");
        }
        return false;
    }

    m_secureStoreRoot = path;
    if (!m_secureStoreAlreadyOpened) {
        m_secureStorePasswordHash = passwordHash;
        m_secureStorePasswordVerified = true;
    }
    QSaveFile marker(QDir(m_secureStoreRoot).filePath(
        QStringLiteral(".nextcloud-initialized")));
    if (!marker.open(QIODevice::WriteOnly)
        || marker.write("1", 1) != 1
        || !marker.commit()) {
        marker.cancelWriting();
        *failure = tr("Could not initialize Aurora secure storage. Credentials were not saved.");
        return false;
    }
    QSettings settings;
    settings.setValue(QStringLiteral("secureStore/path"), path);
    settings.sync();
    return true;
}

bool NextcloudClient::saveCredentials()
{
    if (!m_tokenLogin && m_secureStoreRoot.isEmpty())
        return false;

    QJsonObject credentials;
    credentials.insert(QStringLiteral("server"),
                       m_davUrl.toString(QUrl::FullyEncoded));
    credentials.insert(QStringLiteral("collection"),
                       m_collectionUrl.toString(QUrl::FullyEncoded));
    credentials.insert(QStringLiteral("username"), m_pendingUsername);
    credentials.insert(QStringLiteral("password"), m_pendingPassword);

    if (m_tokenLogin) {
        credentials.insert(QStringLiteral("kind"), QStringLiteral("nextcloud-login-v2"));
        QString failure;
        return TokenStore(tokenDirectory()).save(credentials, &failure);
    }

    QSaveFile file(credentialsPath());
    if (!file.open(QIODevice::WriteOnly))
        return false;
    const QByteArray data = QJsonDocument(credentials).toJson(QJsonDocument::Compact);
    if (file.write(data) != data.size()) {
        file.cancelWriting();
        return false;
    }
    return file.commit();
}

bool NextcloudClient::loadCredentials(const QString &storePath)
{
    QJsonObject credentials;
    if (storePath == tokenDirectory()) {
        QString failure;
        if (!TokenStore(storePath).load(&credentials, &failure)
            || credentials.value(QStringLiteral("kind")).toString()
                   != QStringLiteral("nextcloud-login-v2"))
            return false;
    } else {
        QFile file(QDir(storePath).filePath(QStringLiteral("credentials.json")));
        if (!file.open(QIODevice::ReadOnly))
            return false;
        QJsonParseError parseError;
        const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
        if (parseError.error != QJsonParseError::NoError || !document.isObject())
            return false;
        credentials = document.object();
    }
    const QUrl server(credentials.value(QStringLiteral("server")).toString(),
                      QUrl::StrictMode);
    const QUrl collection(credentials.value(QStringLiteral("collection")).toString(),
                          QUrl::StrictMode);
    const QString username = credentials.value(QStringLiteral("username")).toString();
    const QString password = credentials.value(QStringLiteral("password")).toString();
    QString davPath = server.path(QUrl::FullyEncoded);
    if (!davPath.endsWith(QLatin1Char('/')))
        davPath += QLatin1Char('/');
    const QString collectionPath = collection.path(QUrl::FullyEncoded);
    const QString collectionPrefix = davPath + QStringLiteral("files/");
    QString encodedUserId = collectionPath.mid(collectionPrefix.size());
    if (encodedUserId.endsWith(QLatin1Char('/')))
        encodedUserId.chop(1);
    const QString userId = QUrl::fromPercentEncoding(encodedUserId.toUtf8());
    if (!server.isValid() || !collection.isValid() || username.isEmpty()
        || username.contains(QLatin1Char(':'))
        || username.contains(QLatin1Char('/')) || username.contains(QLatin1Char('\\'))
        || !server.path().endsWith(QStringLiteral("/remote.php/dav/"))
        || password.isEmpty()
        || server.scheme().compare(QStringLiteral("https"), Qt::CaseInsensitive) != 0
        || collection.scheme().compare(QStringLiteral("https"), Qt::CaseInsensitive) != 0
        || server.host().compare(collection.host(), Qt::CaseInsensitive) != 0
        || server.port(443) != collection.port(443)
        || !server.userInfo().isEmpty() || !collection.userInfo().isEmpty()
        || server.hasQuery() || server.hasFragment()
        || collection.hasQuery() || collection.hasFragment()
        || !collectionPath.startsWith(collectionPrefix)
        || !collectionPath.endsWith(QLatin1Char('/'))
        || userId.isEmpty() || userId == QStringLiteral(".") || userId == QStringLiteral("..")
        || userId.contains(QLatin1Char('/')) || userId.contains(QLatin1Char('\\'))) {
        return false;
    }

    m_davUrl = server;
    m_collectionUrl = collection;
    m_pendingUsername = username;
    m_authorizationHeader = "Basic "
        + (username.toUtf8() + ':' + password.toUtf8()).toBase64();
    return true;
}

QString NextcloudClient::secureStorePath() const
{
    QSettings settings;
    const QString savedPath = settings.value(
        QStringLiteral("secureStore/path")).toString();
    if (!savedPath.isEmpty() && QFileInfo(savedPath).isDir()
        && (QFileInfo(QDir(savedPath).filePath(
                QStringLiteral("credentials.json"))).isFile()
            || QFileInfo(QDir(savedPath).filePath(
                QStringLiteral(".nextcloud-initialized"))).isFile()))
        return savedPath;
    return QString();
}

QString NextcloudClient::credentialsPath() const
{
    return QDir(m_secureStoreRoot).filePath(QStringLiteral("credentials.json"));
}

QString NextcloudClient::tokenDirectory() const
{
    return QDir(Aurora::Application::filesDir(false).path())
        .filePath(QStringLiteral("NextcloudSession"));
}

QString NextcloudClient::accountSetting(const QString &key) const
{
    return QStringLiteral("accounts/") + m_accountId + QLatin1Char('/') + key;
}

bool NextcloudClient::selectAccount()
{
    if (m_collectionUrl.isEmpty())
        return false;
    m_accountId = QString::fromLatin1(QCryptographicHash::hash(
        m_collectionUrl.toString(QUrl::FullyEncoded).toUtf8(),
        QCryptographicHash::Sha256).toHex());
    m_cacheRoot = QDir(Aurora::Application::filesDir(false).path())
        .filePath(QStringLiteral("NextcloudAccounts/") + m_accountId);
    if (!QDir().mkpath(m_cacheRoot))
        return false;
    QString cleanupError;
    if (!purgeLegacyFileCache(&cleanupError)) {
        setErrorMessage(cleanupError);
        return false;
    }
    m_cachedDirectories = QJsonObject();
    m_directoryCache.clear();
    loadLocalState();
    loadCachedAppBarData();
    emit pinsChanged();
    return true;
}

void NextcloudClient::loadCachedAppBarData()
{
    if (m_accountId.isEmpty())
        return;
    QString name = m_pendingUsername.trimmed();
    QVariantMap quota;
    QSettings settings;
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        qWarning("Could not read the app bar cache.");
    } else {
        const QString savedName = settings.value(
            accountSetting(QStringLiteral("appBar/displayName"))).toString().trimmed();
        if (!savedName.isEmpty())
            name = savedName;
        const QVariantMap savedQuota = settings.value(
            accountSetting(QStringLiteral("appBar/storageQuota"))).toMap();
        bool usedOk = false, totalOk = false;
        const qlonglong used = savedQuota.value(QStringLiteral("used")).toLongLong(&usedOk);
        const qlonglong total = savedQuota.value(QStringLiteral("total")).toLongLong(&totalOk);
        if (usedOk && used >= 0
            && (savedQuota.value(QStringLiteral("unlimited")).toBool() || (totalOk && total >= 0)))
            quota = savedQuota;
    }
    m_profileDisplayName = name;
    m_storageQuota = quota;
    emit profileChanged();
    emit storageQuotaChanged();
}

bool NextcloudClient::purgeLegacyFileCache(QString *failure)
{
    QSettings settings;
    const QString key = accountSetting(QStringLiteral("offline/legacyCacheRemoved"));
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        *failure = tr("Could not read the old file cache cleanup state.");
        return false;
    }
    if (settings.value(key, false).toBool())
        return true;
    QLockFile cleanupLock(QDir(m_cacheRoot).filePath(QStringLiteral("sync.lock")));
    if (!cleanupLock.tryLock()) {
        *failure = tr("The old file cache cannot be removed while another sync is running.");
        return false;
    }
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        *failure = tr("Could not read the old file cache cleanup state.");
        return false;
    }
    if (settings.value(key, false).toBool())
        return true;
    if (!removeLegacyFileCache(m_cacheRoot, failure))
        return false;
    settings.setValue(key, true);
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        *failure = tr("The old file cache was removed, but its cleanup state could not be saved.");
        return false;
    }
    return true;
}

void NextcloudClient::loadLocalState()
{
    QSettings settings;
    settings.sync();
    m_lastSync = settings.value(accountSetting(QStringLiteral("offline/lastSync"))).toString();
    m_lastConnection = settings.value(
        accountSetting(QStringLiteral("connection/lastSuccess"))).toDateTime();
    m_syncStatus = settings.value(accountSetting(QStringLiteral("offline/syncStatus"))).toString();
    if (settings.value(
            accountSetting(QStringLiteral("offline/syncInProgress")), false).toBool()) {
        QLockFile lock(QDir(m_cacheRoot).filePath(QStringLiteral("sync.lock")));
        if (lock.tryLock()) {
            settings.sync();
            if (settings.status() == QSettings::NoError
                && settings.value(accountSetting(QStringLiteral("offline/syncInProgress")),
                                  false).toBool()) {
                m_syncStatus = tr("An earlier sync may have been interrupted; retry to finish.");
                settings.setValue(accountSetting(QStringLiteral("offline/syncStatus")), m_syncStatus);
                settings.remove(accountSetting(QStringLiteral("offline/syncInProgress")));
                settings.remove(accountSetting(QStringLiteral("offline/backgroundProgress")));
                settings.setValue(accountSetting(QStringLiteral("offline/syncComplete")), false);
                settings.setValue(accountSetting(QStringLiteral("offline/syncFailed")), true);
                settings.sync();
            }
        } else if (lock.error() != QLockFile::LockFailedError) {
            setErrorMessage(tr("The sync lock could not be checked for an interrupted sync."));
        }
        if (settings.status() != QSettings::NoError)
            setErrorMessage(tr("The sync state could not be read or saved."));
    }

    QFile directoriesFile(QDir(m_cacheRoot).filePath(QStringLiteral("directories.json")));
    if (directoriesFile.open(QIODevice::ReadOnly)) {
        const QJsonDocument document = QJsonDocument::fromJson(directoriesFile.readAll());
        if (document.isObject()) {
            m_cachedDirectories = document.object();
            m_directoryCache = jsonObjectToVariantMap(m_cachedDirectories);
        }
    }
}

bool NextcloudClient::saveDirectoryCache()
{
    QSaveFile file(QDir(m_cacheRoot).filePath(QStringLiteral("directories.json")));
    if (!file.open(QIODevice::WriteOnly))
        return false;
    const QByteArray data = QJsonDocument(m_cachedDirectories)
        .toJson(QJsonDocument::Compact);
    return file.write(data) == data.size() && file.commit();
}

bool NextcloudClient::saveDirectoryListing(const QString &path,
                                            const QVariantList &files)
{
    QJsonArray array;
    for (const QVariant &entry : files)
        array.append(QJsonObject::fromVariantMap(entry.toMap()));
    const QJsonObject previous = m_cachedDirectories;
    m_cachedDirectories.insert(path, array);
    if (!saveDirectoryCache()) {
        m_cachedDirectories = previous;
        return false;
    }
    m_directoryCache.insert(path, files);
    emit recentFilesChanged();
    return true;
}

bool NextcloudClient::parseCurrentUserId(const QByteArray &response,
                                         QString *userId,
                                         QString *failure) const
{
    QXmlStreamReader xml(response);
    bool sawMultistatus = false;
    QString principalHref;

    while (!xml.atEnd()) {
        xml.readNext();
        if (!xml.isStartElement())
            continue;

        if (!sawMultistatus) {
            if (xml.name() != QStringLiteral("multistatus")
                || xml.namespaceUri() != QStringLiteral("DAV:")) {
                *failure = tr("Nextcloud returned an invalid WebDAV principal response.");
                return false;
            }
            sawMultistatus = true;
        } else if (xml.name() == QStringLiteral("current-user-principal")
                   && xml.namespaceUri() == QStringLiteral("DAV:")) {
            while (xml.readNextStartElement()) {
                if (xml.name() == QStringLiteral("href")
                    && xml.namespaceUri() == QStringLiteral("DAV:")) {
                    principalHref = xml.readElementText();
                    break;
                }
                xml.skipCurrentElement();
            }
            break;
        }
    }

    if (xml.hasError() || !sawMultistatus) {
        *failure = tr("Nextcloud returned an invalid WebDAV principal response.");
        return false;
    }
    if (principalHref.trimmed().isEmpty()) {
        *failure = tr("Nextcloud did not provide an account WebDAV principal. "
                      "Check the server address and account access.");
        return false;
    }

    const QUrl href = QUrl::fromEncoded(principalHref.trimmed().toUtf8(),
                                        QUrl::StrictMode);
    const QUrl principalUrl = m_davUrl.resolved(href);
    if (!href.isValid()
        || !isTrustedUrl(principalUrl)
        || principalUrl.hasQuery()
        || principalUrl.hasFragment()) {
        *failure = tr("Nextcloud returned an invalid or foreign account principal. "
                      "Use the HTTPS address of the same Nextcloud server.");
        return false;
    }

    const QString principalPath = principalUrl.path(QUrl::FullyEncoded);
    const QString expectedPrefix = m_davUrl.path(QUrl::FullyEncoded)
        + QStringLiteral("principals/users/");
    if (!principalPath.startsWith(expectedPrefix)
        || !principalPath.endsWith(QLatin1Char('/'))) {
        *failure = tr("Nextcloud returned an unsupported account principal path.");
        return false;
    }

    QString encodedId = principalPath.mid(expectedPrefix.size());
    encodedId.chop(1);
    const QString resolvedId = QUrl::fromPercentEncoding(encodedId.toUtf8());
    if (encodedId.isEmpty() || encodedId.contains(QLatin1Char('/'))
        || resolvedId.isEmpty() || resolvedId == QStringLiteral(".")
        || resolvedId == QStringLiteral("..")
        || resolvedId.contains(QLatin1Char('/'))
        || resolvedId.contains(QLatin1Char('\\'))) {
        *failure = tr("Nextcloud returned an invalid account identifier in its WebDAV principal.");
        return false;
    }

    for (int i = 0; i < resolvedId.size(); ++i) {
        if (resolvedId.at(i).category() == QChar::Other_Control) {
            *failure = tr("Nextcloud returned an invalid account identifier in its WebDAV principal.");
            return false;
        }
    }

    *userId = resolvedId;
    return true;
}

QVariantMap NextcloudClient::parseResponse(QXmlStreamReader &xml) const
{
    return WebDavParser::parseResponse(xml);
}

bool NextcloudClient::parseFiles(const QByteArray &response,
                                const QString &directory,
                                QVariantList *files,
                                QString *failure,
                                bool requireSelf,
                                QByteArray *selfEtag) const
{
    QVariantList result;
    QByteArray resultEtag;
    QXmlStreamReader xml(response);
    bool sawMultistatus = false;
    bool sawSelf = false;
    const QUrl directoryUrl = remoteUrl(directory, true);
    if (!isTrustedUrl(directoryUrl)) {
        *failure = tr("The requested folder is outside the configured Nextcloud account.");
        return false;
    }

    while (!xml.atEnd()) {
        xml.readNext();
        if (!xml.isStartElement())
            continue;
        if (!sawMultistatus) {
            if (xml.name() != QStringLiteral("multistatus")
                || xml.namespaceUri() != QStringLiteral("DAV:")) {
                *failure = tr("Nextcloud returned an invalid WebDAV file listing.");
                return false;
            }
            sawMultistatus = true;
        } else if (xml.name() == QStringLiteral("response")) {
            const QVariantMap entry = parseResponse(xml);
            const QString href = entry.value(QStringLiteral("href")).toString();
            if (href.isEmpty()
                || entry.value(QStringLiteral("responseError")).toBool()
                || !entry.value(QStringLiteral("hasResourceType")).toBool()) {
                *failure = tr("Nextcloud returned an incomplete WebDAV listing.");
                return false;
            }

            const QUrl entryHref = QUrl::fromEncoded(href.toUtf8(), QUrl::StrictMode);
            const QUrl entryUrl = directoryUrl.resolved(entryHref);
            if (!entryHref.isValid() || !isTrustedUrl(entryUrl)
                || entryUrl.hasQuery() || entryUrl.hasFragment()) {
                *failure = tr("Nextcloud returned an invalid or foreign file path.");
                return false;
            }

            const QString rootPath = m_collectionUrl.path(QUrl::FullyEncoded);
            const QString entryPath = entryUrl.path(QUrl::FullyEncoded);
            if (!entryPath.startsWith(rootPath)) {
                *failure = tr("Nextcloud returned a file outside the account's WebDAV folder.");
                return false;
            }

            QString relativePath = QUrl::fromPercentEncoding(
                entryPath.mid(rootPath.size()).toUtf8());
            if (relativePath.endsWith(QLatin1Char('/')))
                relativePath.chop(1);
            if (relativePath == directory) {
                if (requireSelf
                    && (!entry.value(QStringLiteral("isDirectory")).toBool() || sawSelf)) {
                    *failure = tr("Nextcloud returned an invalid folder listing.");
                    return false;
                }
                sawSelf = true;
                resultEtag = entry.value(QStringLiteral("etag")).toString().toUtf8();
                continue;
            }

            const QString expectedParent = directory.isEmpty()
                ? QString() : directory + QLatin1Char('/');
            if (!relativePath.startsWith(expectedParent)) {
                *failure = tr("Nextcloud returned a file outside the requested folder.");
                return false;
            }
            QString name = relativePath.mid(expectedParent.size());
            if (name.isEmpty() || name.contains(QLatin1Char('/'))
                || name.contains(QLatin1Char('\\'))
                || name == QStringLiteral(".") || name == QStringLiteral("..")) {
                *failure = tr("Nextcloud returned an unsafe file name.");
                return false;
            }

            bool hasControlCharacter = false;
            for (int i = 0; i < name.size(); ++i) {
                if (name.at(i).category() == QChar::Other_Control) {
                    hasControlCharacter = true;
                    break;
                }
            }
            if (hasControlCharacter) {
                *failure = tr("Nextcloud returned an unsafe file name.");
                return false;
            }

            QVariantMap file;
            file.insert(QStringLiteral("name"), name);
            file.insert(QStringLiteral("path"), relativePath);
            file.insert(QStringLiteral("isDirectory"),
                        entry.value(QStringLiteral("isDirectory")).toBool());
            file.insert(QStringLiteral("size"),
                        entry.value(QStringLiteral("size"),
                                    QVariant::fromValue<qulonglong>(0)));
            file.insert(QStringLiteral("sizeKnown"),
                        entry.contains(QStringLiteral("size")));
            file.insert(QStringLiteral("modified"),
                        entry.value(QStringLiteral("modified")).toString());
            file.insert(QStringLiteral("etag"),
                        entry.value(QStringLiteral("etag")).toString());
            file.insert(QStringLiteral("contentType"),
                        entry.value(QStringLiteral("contentType")).toString());
            const QString ownerId = entry.value(QStringLiteral("ownerId")).toString();
            const QString collectionPath = m_collectionUrl.path(QUrl::FullyEncoded);
            const QString userPrefix = QStringLiteral("files/");
            const int userStart = collectionPath.lastIndexOf(userPrefix);
            QString currentUserId;
            if (userStart >= 0) {
                QString encodedUserId = collectionPath.mid(userStart + userPrefix.size());
                if (encodedUserId.endsWith(QLatin1Char('/')))
                    encodedUserId.chop(1);
                currentUserId = QUrl::fromPercentEncoding(encodedUserId.toUtf8());
            }
            const QStringList shareTypes = entry.value(
                QStringLiteral("shareTypes")).toStringList();
            if (!ownerId.isEmpty() && !currentUserId.isEmpty()) {
                if (ownerId == currentUserId && !shareTypes.isEmpty())
                    file.insert(QStringLiteral("shareDirection"),
                                QStringLiteral("shared-by-me"));
                else if (ownerId != currentUserId)
                    file.insert(QStringLiteral("shareDirection"),
                                QStringLiteral("shared-with-me"));
            }
            result.append(file);
        }
    }

    if (!sawMultistatus || xml.hasError() || (requireSelf && !sawSelf)) {
        *failure = tr("Nextcloud returned an invalid WebDAV file listing.");
        return false;
    }
    *files = result;
    if (selfEtag)
        *selfEtag = resultEtag;
    return true;
}

QUrl NextcloudClient::remoteUrl(const QString &path, bool isDirectory) const
{
    QUrl url = m_collectionUrl;
    QString urlPath = m_collectionUrl.path();
    if (!urlPath.endsWith(QLatin1Char('/')))
        urlPath += QLatin1Char('/');
    if (!path.isEmpty()) {
        urlPath += path;
        if (isDirectory && !urlPath.endsWith(QLatin1Char('/')))
            urlPath += QLatin1Char('/');
    }
    url.setPath(urlPath);
    return url;
}

bool NextcloudClient::isTrustedUrl(const QUrl &url) const
{
    const QUrl base = m_davUrl;
    return url.isValid()
        && url.scheme().compare(QStringLiteral("https"), Qt::CaseInsensitive) == 0
        && url.host().compare(base.host(), Qt::CaseInsensitive) == 0
        && url.port(443) == base.port(443)
        && url.userInfo().isEmpty();
}

QString NextcloudClient::fileHash(const QString &path) const
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return QString();
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!hash.addData(&file))
        return QString();
    return QString::fromLatin1(hash.result().toHex());
}

void NextcloudClient::downloadFile(
    const QString &remotePath,
    const QString &name,
    const QString &targetPath,
    const QByteArray &ifNoneMatch,
    const std::function<void(bool, const QString &, bool, const QByteArray &, bool)> &handler,
    const QByteArray &ifMatch,
    qint64 maxBytes,
    bool independentOpen)
{
    const QUrl url = remoteUrl(remotePath, false);
    if (!isTrustedUrl(url)) {
        handler(false, tr("Refusing to download a file outside the configured HTTPS server."),
                false, QByteArray(), false);
        return;
    }
    if ((independentOpen ? m_activeOpenDownloads : m_activeDownloads).contains(remotePath)) {
        handler(false, tr("This file is already being downloaded."), false, QByteArray(), false);
        return;
    }

    if (!QDir().mkpath(QFileInfo(targetPath).absolutePath())) {
        handler(false, tr("Could not create temporary storage."), false, QByteArray(), false);
        return;
    }
    QSaveFile *output = new QSaveFile(targetPath, this);
    if (!output->open(QIODevice::WriteOnly)) {
        delete output;
        handler(false, tr("Could not write to temporary storage."), false, QByteArray(), false);
        return;
    }

    QNetworkRequest request(url);
    request.setRawHeader("Authorization", m_authorizationHeader);
    if (!ifNoneMatch.isEmpty())
        request.setRawHeader("If-None-Match", ifNoneMatch);
    if (!ifMatch.isEmpty())
        request.setRawHeader("If-Match", ifMatch);
    request.setAttribute(QNetworkRequest::FollowRedirectsAttribute, false);
    QNetworkReply *reply = m_network->get(request);
    if (independentOpen) {
        m_openReplies.append(reply);
        m_activeOpenDownloads.insert(remotePath);
        m_openDownloadProgress.insert(remotePath, -1.0);
        emit downloadProgressChanged();
    } else {
        m_replies.append(reply);
        m_activeDownloads.insert(remotePath);
    }
    if (!independentOpen && ifNoneMatch.isEmpty())
        setDownloadProgress(remotePath, 0, -1);
    const quint64 requestId = independentOpen ? m_openRequestId : m_requestId;
    connect(reply, &QNetworkReply::downloadProgress, this,
            [this, reply, remotePath, requestId, independentOpen](qint64 received, qint64 total) {
        if (requestId != (independentOpen ? m_openRequestId : m_requestId)
            || reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200)
            return;
        if (independentOpen) {
            const double fraction = total > 0
                ? qBound(0.0, static_cast<double>(received) / total, 1.0) : -1.0;
            m_openDownloadProgress.insert(remotePath, fraction);
            emit downloadProgressChanged();
        } else {
            setDownloadProgress(remotePath, received, total);
        }
    });
    const QSharedPointer<bool> limitExceeded(new bool(false));
    connect(reply, &QIODevice::readyRead, this, [reply, output, maxBytes, limitExceeded]() {
        const QByteArray chunk = reply->readAll();
        if (maxBytes >= 0 && (output->pos() > maxBytes
                             || chunk.size() > maxBytes - output->pos())) {
            *limitExceeded = true;
            reply->abort();
            return;
        }
        if (output->write(chunk) != chunk.size())
            reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, output, remotePath, name, ifNoneMatch, handler, requestId,
             maxBytes, limitExceeded, independentOpen]() {
        if (independentOpen)
            m_openReplies.removeAll(reply);
        else
            m_replies.removeAll(reply);
        if (requestId != (independentOpen ? m_openRequestId : m_requestId)) {
            output->cancelWriting();
            output->deleteLater();
            reply->deleteLater();
            return;
        }
        if (independentOpen)
            m_activeOpenDownloads.remove(remotePath);
        else
            m_activeDownloads.remove(remotePath);
        const bool progressRemoved = independentOpen
            ? m_openDownloadProgress.remove(remotePath) : m_downloadProgress.remove(remotePath);
        if (progressRemoved) {
            emit downloadProgressChanged();
            if (!independentOpen)
                publishBackgroundProgress(true);
        }
        const QByteArray tail = reply->readAll();
        if (maxBytes >= 0 && (output->pos() > maxBytes
                             || tail.size() > maxBytes - output->pos()))
            *limitExceeded = true;
        const bool wroteTail = !*limitExceeded && output->write(tail) == tail.size();
        const int status = reply->attribute(
            QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QString failure;
        bool success = false;
        bool notModified = false;
        if (*limitExceeded) {
            failure = tr("The file is larger than the automatic download limit.");
        } else if (reply->error() != QNetworkReply::NoError) {
            failure = reply->errorString();
        } else if (status == 304 && !ifNoneMatch.isEmpty()) {
            output->cancelWriting();
            success = true;
            notModified = true;
        } else if (status != 200) {
            failure = tr("Nextcloud returned HTTP %1 while downloading %2.")
                .arg(status).arg(name);
        } else if (!wroteTail) {
            failure = tr("Could not write the downloaded file to temporary storage.");
        } else if (!output->commit()) {
            failure = tr("Could not finish saving the downloaded file.");
        } else {
            success = true;
        }
        if (!success)
            output->cancelWriting();
        output->deleteLater();
        reply->deleteLater();
        handler(success, failure, notModified, reply->rawHeader("ETag"),
                status == 0 && isConnectionFailure(reply->error()));
    });
}

void NextcloudClient::setDownloadProgress(const QString &path, qint64 received, qint64 total)
{
    const double fraction = total > 0
        ? qBound(0.0, static_cast<double>(received) / total, 1.0) : -1.0;
    m_downloadProgress.insert(path, fraction);
    emit downloadProgressChanged();
    publishBackgroundProgress(false);
}

void NextcloudClient::updateBackgroundTaskState(RuntimeManager::Task::State state)
{
    const bool wasRunning = m_backgroundTaskState == RuntimeManager::Task::Running;
    if (!wasRunning && state == RuntimeManager::Task::Running)
        m_backgroundRefreshEmitted = false;
    m_backgroundTaskState = state;
    if (state == RuntimeManager::Task::Running && m_authenticated && !m_isBackgroundSync) {
        readBackgroundProgress();
        m_backgroundProgressTimer.start();
    } else {
        m_backgroundProgressTimer.stop();
        refreshBackgroundActivity();
        if (wasRunning && m_authenticated && !m_syncing && !m_backgroundSyncing) {
            loadLocalState();
            readBackgroundSharedStatus();
            emit syncStatusChanged();
            emit offlineListSyncedChanged();
            if (!m_backgroundRefreshEmitted) {
                m_backgroundRefreshEmitted = true;
                emit listingRefreshRequested();
            }
        }
    }
}

void NextcloudClient::readBackgroundProgress()
{
    refreshBackgroundActivity();
    if (!m_backgroundSyncing)
        return;
    QSettings settings;
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        qWarning("Could not read background sync progress.");
        return;
    }
    const QVariantMap progress = settings.value(
        accountSetting(QStringLiteral("offline/backgroundProgress"))).toMap();
    if (m_backgroundDownloadProgress != progress) {
        m_backgroundDownloadProgress = progress;
        emit backgroundProgressChanged();
    }
}

void NextcloudClient::refreshBackgroundActivity()
{
    bool active = false;
    if (m_backgroundTaskState == RuntimeManager::Task::Running
        && m_authenticated && !m_isBackgroundSync && !m_syncing
        && !m_accountId.isEmpty()) {
        QSettings settings;
        settings.sync();
        if (settings.status() != QSettings::NoError) {
            setErrorMessage(tr("The background sync state could not be read."));
            return;
        }
        if (settings.value(accountSetting(QStringLiteral("offline/syncInProgress")),
                           false).toBool()) {
            QLockFile lock(QDir(m_cacheRoot).filePath(QStringLiteral("sync.lock")));
            if (!lock.tryLock()) {
                if (lock.error() != QLockFile::LockFailedError) {
                    setErrorMessage(tr("The background sync lock could not be checked."));
                    return;
                }
                active = true;
            }
        }
    }
    if (m_backgroundSyncing == active)
        return;
    const bool finished = m_backgroundSyncing && !active;
    m_backgroundSyncing = active;
    if (!active)
        m_backgroundDownloadProgress.clear();
    emit backgroundProgressChanged();
    if (finished && !m_syncing) {
        loadLocalState();
        emit filesChanged();
        emit recentFilesChanged();
        emit syncStatusChanged();
        emit lastSyncChanged();
        emit offlineListSyncedChanged();
        if (!m_backgroundRefreshEmitted) {
            m_backgroundRefreshEmitted = true;
            emit listingRefreshRequested();
        }
    }
}

void NextcloudClient::publishBackgroundProgress(bool force)
{
    if (!m_isBackgroundSync || m_accountId.isEmpty())
        return;
    if (!force && m_backgroundProgressThrottle.isValid()
        && m_backgroundProgressThrottle.elapsed() < 250)
        return;
    QSettings settings;
    settings.setValue(accountSetting(QStringLiteral("offline/backgroundProgress")),
                      m_downloadProgress);
    settings.sync();
    if (settings.status() != QSettings::NoError)
        qWarning("Could not save background sync progress.");
    m_backgroundProgressThrottle.restart();
}

QVariantMap NextcloudClient::pinMap() const
{
    if (m_accountId.isEmpty())
        return QVariantMap();
    QSettings settings;
    return settings.value(accountSetting(QStringLiteral("offline/pins"))).toMap();
}

bool NextcloudClient::pathIsWithin(const QString &path,
                                   const QString &parent) const
{
    if (parent.isEmpty())
        return true;
    return path == parent || path.startsWith(parent + QLatin1Char('/'));
}

QString NextcloudClient::parentPath(const QString &path) const
{
    const int separator = path.lastIndexOf(QLatin1Char('/'));
    return separator < 0 ? QString() : path.left(separator);
}

void NextcloudClient::configureBackgroundTask()
{
    if (!m_persistentFeaturesAvailable || !m_tokenLogin)
        return;
    if (m_scheduleRequested || m_scheduleMigrationPending
        || m_backgroundTaskState == RuntimeManager::Task::Running
        || m_backgroundTaskState == RuntimeManager::Task::Unknown)
        return;
    if (m_backgroundTaskState == RuntimeManager::Task::Waiting) {
        QSettings settings;
        if (settings.value(accountSetting(QStringLiteral("offline/backgroundScheduleVersion")),
                           0).toInt() >= kBackgroundScheduleVersion)
            return;
        m_scheduleMigrationPending = true;
        m_backgroundTask.stop(RuntimeManager::Task::StopFlag::Disable,
                              [this](const RuntimeManager::Error &error) {
            if (error.isError()) {
                m_scheduleMigrationPending = false;
                reportBackgroundSchedulingError(error);
            }
        });
        return;
    }
    startBackgroundTask(kSyncMaximumSeconds);
}

void NextcloudClient::startBackgroundTask(int maximumSeconds)
{
    QSettings settings;
    settings.setValue(accountSetting(QStringLiteral("offline/backgroundMaximumSeconds")),
                      maximumSeconds);
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        setSecureStorageWarning(tr("The background sync state could not be saved."));
        return;
    }

    m_backgroundTask.withInterval(kSyncIntervalSeconds)
        .withAutostart(true)
        .withMaximumRunningTime(maximumSeconds);
    const quint64 requestId = m_requestId;
    m_scheduleRequested = true;
    m_backgroundTask.start([this, requestId, maximumSeconds](const RuntimeManager::Error &error) {
        handleBackgroundScheduleResult(error, requestId, maximumSeconds);
    });
}

void NextcloudClient::handleBackgroundScheduleResult(const RuntimeManager::Error &error,
                                                      quint64 requestId, int maximumSeconds)
{
    if (requestId != m_requestId || !error.isError())
        return;
    m_scheduleRequested = false;
    if (error.code() == RuntimeManager::Error::InvalidParameters
        && maximumSeconds == kSyncMaximumSeconds) {
        startBackgroundTask(kSyncFallbackMaximumSeconds);
        return;
    }
    reportBackgroundSchedulingError(error);
}

int NextcloudClient::backgroundDeadlineSeconds() const
{
    const int maximumSeconds = QSettings().value(
        accountSetting(QStringLiteral("offline/backgroundMaximumSeconds")),
        kSyncMaximumSeconds).toInt();
    return maximumSeconds == kSyncFallbackMaximumSeconds
        ? kSyncFallbackDeadlineSeconds : kSyncDeadlineSeconds;
}

void NextcloudClient::reportBackgroundSchedulingError(const RuntimeManager::Error &error)
{
    const QString detail = error.message().trimmed();
    m_scheduleWarning = tr("Background sync could not be scheduled (error %1). "
                           "Manual sync remains available.").arg(error.code());
    if (!detail.isEmpty())
        m_scheduleWarning += QLatin1Char(' ') + detail;
    else if (error.code() == RuntimeManager::Error::InvalidParameters)
        m_scheduleWarning += tr(" Aurora reported invalid parameters without details.");
    setSecureStorageWarning(m_scheduleWarning);
}

void NextcloudClient::backgroundSyncTimedOut()
{
    if (m_isBackgroundSync && (m_sharedScanBusy || m_sharedApplyPending)) {
        ++m_requestId;
        const QList<QNetworkReply *> replies = m_replies;
        m_replies.clear();
        for (QNetworkReply *reply : replies) {
            if (reply)
                reply->abort();
        }
        const QString error = tr("The background sync reached its time limit.");
        if (m_sharedScanBusy)
            finishSharedScan(error);
        else
            finishSharedApply(false, error);
    }
}

void NextcloudClient::setBusy(bool value)
{
    if (m_busy == value)
        return;
    m_busy = value;
    emit busyChanged();
}

void NextcloudClient::setAuthenticated(bool value)
{
    if (m_authenticated == value)
        return;
    m_authenticated = value;
    updateBackgroundTaskState(m_backgroundTask.state());
    emit authenticatedChanged();
    emit onlineReadyChanged();
}

void NextcloudClient::setRestoreOffline(bool value)
{
    if (m_restoreOffline == value)
        return;
    m_restoreOffline = value;
    emit onlineReadyChanged();
}

void NextcloudClient::setSessionNotice(const QString &value)
{
    if (m_sessionNotice == value)
        return;
    m_sessionNotice = value;
    emit sessionNoticeChanged();
}

bool NextcloudClient::requireOnline()
{
    if (onlineReady())
        return true;
    setErrorMessage(tr("This action requires a connection. Saved offline files can still be opened."));
    return false;
}

void NextcloudClient::setErrorMessage(const QString &value)
{
    if (m_errorMessage == value)
        return;
    m_errorMessage = value;
    emit errorMessageChanged();
}

void NextcloudClient::setSyncing(bool value)
{
    if (m_syncing == value)
        return;
    m_syncing = value;
    emit syncingChanged();
}

void NextcloudClient::setSyncStatus(const QString &value, bool notify)
{
    if (m_syncStatus == value)
        return;
    m_syncStatus = value;
    QSettings settings;
    if (!m_accountId.isEmpty())
        settings.setValue(accountSetting(QStringLiteral("offline/syncStatus")), value);
    settings.sync();
    emit syncStatusChanged();
    if (notify && !value.isEmpty())
        emit syncStatusNotificationRequested(value);
}

void NextcloudClient::setLastSync(const QString &value)
{
    if (m_lastSync == value)
        return;
    m_lastSync = value;
    QSettings settings;
    if (!m_accountId.isEmpty())
        settings.setValue(accountSetting(QStringLiteral("offline/lastSync")), value);
    settings.sync();
    emit lastSyncChanged();
}

void NextcloudClient::setServerConnected(bool value)
{
    const bool statusChanged = m_serverConnected != value;
    m_serverConnected = value;
    if (value) {
        m_lastConnection = QDateTime::currentDateTimeUtc();
        QSettings settings;
        if (!m_accountId.isEmpty())
            settings.setValue(accountSetting(QStringLiteral("connection/lastSuccess")),
                              m_lastConnection);
        settings.sync();
    }
    if (statusChanged || value)
        emit connectionStatusChanged();
}

void NextcloudClient::setPersistentFeaturesAvailable(bool value)
{
    if (m_persistentFeaturesAvailable == value)
        return;
    m_persistentFeaturesAvailable = value;
    emit persistentFeaturesAvailableChanged();
}

void NextcloudClient::disablePersistentFeatures(const QString &reason)
{
    m_backgroundTask.stop(RuntimeManager::Task::StopFlag::Disable,
                          [](const RuntimeManager::Error &) {});
    m_secureStoreRoot.clear();
    m_secureStoreAlreadyOpened = false;
    m_secureStorePasswordVerified = false;
    m_offlineLoginAllowed = false;
    setPersistentFeaturesAvailable(false);
    setSecureStorageWarning(
        tr("This session is online only; "
           "credentials are not saved, and offline pinning and sync are disabled. "
           "%1").arg(reason));
}

void NextcloudClient::setSecureStorageWarning(const QString &value)
{
    if (m_secureStorageWarning == value)
        return;
    m_secureStorageWarning = value;
    emit secureStorageWarningChanged();
}

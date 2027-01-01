#include "sharedsnapshot.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryFile>
#include <QUuid>
#include <algorithm>

#ifdef Q_OS_UNIX
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#ifdef Q_OS_LINUX
#include <sys/inotify.h>
#endif
#endif

namespace {

const QString placeholderSuffix = QStringLiteral(".aurooo");
const QByteArray placeholderMagic("\0AUROOO\1", 8);

bool safeRelativePath(const QString &path)
{
    if (path.isEmpty() || path.startsWith(QLatin1Char('/'))
        || path.endsWith(QLatin1Char('/')) || path.contains(QLatin1Char('\\')))
        return false;
    for (const QString &part : path.split(QLatin1Char('/'))) {
        if (part.isEmpty() || part == QStringLiteral(".") || part == QStringLiteral(".."))
            return false;
        for (const QChar ch : part) {
            if (ch.category() == QChar::Other_Control)
                return false;
        }
    }
    return true;
}

bool readFile(const QString &path, QByteArray *hash, QByteArray *content)
{
    QFile file(path);
#ifdef Q_OS_UNIX
    const int fd = ::open(QFile::encodeName(path).constData(),
                          O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return false;
    struct stat before;
    if (::fstat(fd, &before) != 0 || !S_ISREG(before.st_mode)) {
        ::close(fd);
        return false;
    }
    if (!file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
        ::close(fd);
        return false;
    }
#else
    if (QFileInfo(path).isSymLink())
        return false;
    if (!file.open(QIODevice::ReadOnly))
        return false;
#endif
    QCryptographicHash digest(QCryptographicHash::Sha256);
    while (!file.atEnd()) {
        const QByteArray chunk = file.read(65536);
        if (chunk.isEmpty())
            return false;
        if (content) {
            if (content->size() + chunk.size() > 16384)
                return false;
            content->append(chunk);
        }
        digest.addData(chunk);
    }
    if (file.error() != QFileDevice::NoError)
        return false;
#ifdef Q_OS_UNIX
    struct stat after;
    if (::fstat(file.handle(), &after) != 0 || before.st_dev != after.st_dev
        || before.st_ino != after.st_ino || before.st_size != after.st_size
        || before.st_mtim.tv_sec != after.st_mtim.tv_sec
        || before.st_mtim.tv_nsec != after.st_mtim.tv_nsec)
        return false;
#endif
    *hash = digest.result().toHex();
    return true;
}

bool scanDirectory(const QString &root, const QString &relative,
                   const QString &account,
                   QMap<QString, SyncPlanner::Local> *files,
                   QSet<QString> *directories, QString *error)
{
    const QString path = relative.isEmpty() ? root : QDir(root).filePath(relative);
    const QFileInfo dirInfo(path);
    if (dirInfo.isSymLink() || !dirInfo.isDir() || !dirInfo.isReadable()) {
        *error = QStringLiteral("Cannot read directory: %1").arg(path);
        return false;
    }
    const QFileInfoList entries = QDir(path).entryInfoList(
        QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot,
        QDir::Name);
    for (const QFileInfo &entry : entries) {
        const QString name = entry.fileName();
        const QString itemPath = relative.isEmpty() ? name
            : relative + QLatin1Char('/') + name;
        bool unsafeName = name.contains(QLatin1Char('\\'));
        for (const QChar ch : name) {
            if (ch.category() == QChar::Other_Control)
                unsafeName = true;
        }
        if (unsafeName) {
            *error = QStringLiteral("Unsupported file name in sync folder: %1").arg(itemPath);
            return false;
        }
        if (entry.isSymLink()) {
            *error = QStringLiteral("Symbolic link in sync folder: %1").arg(itemPath);
            return false;
        }
        if (entry.isDir()) {
            directories->insert(itemPath);
            if (!scanDirectory(root, itemPath, account, files, directories, error))
                return false;
            continue;
        }
        if (!entry.isFile()) {
            *error = QStringLiteral("Unsupported item in sync folder: %1").arg(itemPath);
            return false;
        }
        SyncPlanner::Local local;
        QString remotePath = itemPath;
        QByteArray content;
        const bool placeholder = name.endsWith(placeholderSuffix);
        if (!readFile(entry.absoluteFilePath(), &local.hash,
                      placeholder ? &content : nullptr)) {
            *error = QStringLiteral("Cannot read file: %1").arg(itemPath);
            return false;
        }
        if (placeholder) {
            remotePath.chop(placeholderSuffix.size());
            QJsonParseError parseError;
            if (!content.startsWith(placeholderMagic)) {
                *error = QStringLiteral("Invalid placeholder: %1").arg(itemPath);
                return false;
            }
            const QJsonDocument document = QJsonDocument::fromJson(
                content.mid(placeholderMagic.size()), &parseError);
            const QJsonObject data = document.object();
            if (parseError.error != QJsonParseError::NoError
                || !document.isObject()
                || data.value(QStringLiteral("format")).toString()
                       != QStringLiteral("aurooo-placeholder-v1")
                || data.value(QStringLiteral("account")).toString() != account
                || data.value(QStringLiteral("path")).toString() != remotePath
                || remotePath.isEmpty() || remotePath.endsWith(QLatin1Char('/'))) {
                *error = QStringLiteral("Invalid placeholder: %1").arg(itemPath);
                return false;
            }
            local.kind = SyncPlanner::Placeholder;
        } else {
            local.kind = SyncPlanner::File;
        }
        if (files->contains(remotePath) || directories->contains(remotePath)) {
            *error = QStringLiteral("Conflicting local names: %1").arg(remotePath);
            return false;
        }
        files->insert(remotePath, local);
    }
    return true;
}

#ifdef Q_OS_UNIX
bool sameFileState(const struct stat &a, const struct stat &b)
{
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_size == b.st_size
        && a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec
        && a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
}

struct WatchContext {
    int fd;
    QMap<int, QString> *paths;
    bool *valid;
    QMap<int, QSet<QString>> *files;
};

bool scanDirectoryFd(int directory, const QString &relative, const QString &account,
                     QMap<QString, SyncPlanner::Local> *files,
                     QSet<QString> *directories, QString *error,
                     WatchContext *watch = nullptr, const QSet<QByteArray> *filter = nullptr)
{
    struct stat before;
    if (::fstat(directory, &before) != 0 || !S_ISDIR(before.st_mode)) {
        *error = QStringLiteral("Cannot read directory: %1").arg(relative);
        return false;
    }
    if (watch && *watch->valid) {
#ifdef Q_OS_LINUX
        const QByteArray fdPath = QByteArray("/proc/self/fd/") + QByteArray::number(directory);
        const uint32_t mask = IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO
            | IN_CLOSE_WRITE | IN_MODIFY | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF
            | IN_UNMOUNT | IN_ONLYDIR;
        const int id = ::inotify_add_watch(watch->fd, fdPath.constData(), mask);
        if (id < 0 || (watch->paths->contains(id) && watch->paths->value(id) != relative))
            *watch->valid = false;
        else
            watch->paths->insert(id, relative);
#else
        *watch->valid = false;
#endif
    }
    QList<QByteArray> names;
    if (filter) {
        names = filter->values();
    } else {
        const int listingFd = ::dup(directory);
        if (listingFd < 0) {
            *error = QStringLiteral("Cannot read directory: %1").arg(relative);
            return false;
        }
        DIR *listing = ::fdopendir(listingFd);
        if (!listing) {
            ::close(listingFd);
            *error = QStringLiteral("Cannot read directory: %1").arg(relative);
            return false;
        }
        errno = 0;
        while (dirent *entry = ::readdir(listing)) {
            const QByteArray name(entry->d_name);
            if (name != "." && name != "..")
                names.append(name);
            errno = 0;
        }
        const int listingError = errno;
        ::closedir(listing);
        if (listingError) {
            *error = QStringLiteral("Cannot read directory: %1").arg(relative);
            return false;
        }
    }
    std::sort(names.begin(), names.end());
    for (const QByteArray &encoded : names) {
        const QString name = QFile::decodeName(encoded);
        const QString itemPath = relative.isEmpty() ? name
            : relative + QLatin1Char('/') + name;
        if (QFile::encodeName(name) != encoded || !safeRelativePath(itemPath)) {
            *error = QStringLiteral("Unsupported file name in sync folder: %1").arg(itemPath);
            return false;
        }
        struct stat entryStat;
        if (::fstatat(directory, encoded.constData(), &entryStat, AT_SYMLINK_NOFOLLOW) != 0) {
            if (filter && errno == ENOENT)
                continue;
            *error = QStringLiteral("Cannot inspect item: %1").arg(itemPath);
            return false;
        }
        if (S_ISLNK(entryStat.st_mode)) {
            *error = QStringLiteral("Symbolic link in sync folder: %1").arg(itemPath);
            return false;
        }
        if (S_ISDIR(entryStat.st_mode)) {
            const int child = ::openat(directory, encoded.constData(),
                                       O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            struct stat opened;
            if (child < 0 || ::fstat(child, &opened) != 0
                || opened.st_dev != entryStat.st_dev || opened.st_ino != entryStat.st_ino) {
                if (child >= 0)
                    ::close(child);
                *error = QStringLiteral("Cannot open folder safely: %1").arg(itemPath);
                return false;
            }
            directories->insert(itemPath);
            const bool ok = scanDirectoryFd(child, itemPath, account, files, directories, error,
                                            watch);
            ::close(child);
            if (!ok)
                return false;
            continue;
        }
        if (!S_ISREG(entryStat.st_mode)) {
            *error = QStringLiteral("Unsupported item in sync folder: %1").arg(itemPath);
            return false;
        }
        const int fd = ::openat(directory, encoded.constData(),
                                O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        struct stat opened;
        QFile file;
        if (fd < 0 || ::fstat(fd, &opened) != 0 || !S_ISREG(opened.st_mode)
            || opened.st_dev != entryStat.st_dev || opened.st_ino != entryStat.st_ino
            || !file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
            if (fd >= 0)
                ::close(fd);
            *error = QStringLiteral("Cannot open file safely: %1").arg(itemPath);
            return false;
        }
#ifdef Q_OS_LINUX
        if (watch && watch->files && *watch->valid) {
            const QByteArray fdPath = QByteArray("/proc/self/fd/") + QByteArray::number(fd);
            const int id = ::inotify_add_watch(watch->fd, fdPath.constData(),
                IN_MODIFY | IN_ATTRIB | IN_CLOSE_WRITE | IN_DELETE_SELF | IN_MOVE_SELF);
            if (id < 0 || watch->paths->contains(id))
                *watch->valid = false;
            else
                (*watch->files)[id].insert(itemPath);
        }
#endif
        const bool placeholder = name.endsWith(placeholderSuffix);
        QByteArray content;
        QCryptographicHash digest(QCryptographicHash::Sha256);
        while (!file.atEnd()) {
            const QByteArray chunk = file.read(65536);
            if (chunk.isEmpty() || (placeholder && content.size() + chunk.size() > 16384)) {
                *error = QStringLiteral("Cannot read file: %1").arg(itemPath);
                return false;
            }
            if (placeholder)
                content.append(chunk);
            digest.addData(chunk);
        }
        struct stat after;
        if (file.error() != QFileDevice::NoError || ::fstat(file.handle(), &after) != 0
            || !sameFileState(opened, after)) {
            *error = QStringLiteral("File changed while being read: %1").arg(itemPath);
            return false;
        }
        QString remotePath = itemPath;
        SyncPlanner::Local local;
        local.hash = digest.result().toHex();
        if (placeholder) {
            remotePath.chop(placeholderSuffix.size());
            QJsonParseError parseError;
            const QJsonDocument document = QJsonDocument::fromJson(
                content.mid(placeholderMagic.size()), &parseError);
            const QJsonObject data = document.object();
            if (!content.startsWith(placeholderMagic) || !safeRelativePath(remotePath)
                || parseError.error != QJsonParseError::NoError || !document.isObject()
                || data.value(QStringLiteral("format")).toString()
                       != QStringLiteral("aurooo-placeholder-v1")
                || data.value(QStringLiteral("account")).toString() != account
                || data.value(QStringLiteral("path")).toString() != remotePath) {
                *error = QStringLiteral("Invalid placeholder: %1").arg(itemPath);
                return false;
            }
            local.kind = SyncPlanner::Placeholder;
        } else {
            local.kind = SyncPlanner::File;
        }
        if (files->contains(remotePath) || directories->contains(remotePath)) {
            *error = QStringLiteral("Conflicting local names: %1").arg(remotePath);
            return false;
        }
        files->insert(remotePath, local);
    }
    struct stat after;
    if (::fstat(directory, &after) != 0 || !sameFileState(before, after)) {
        *error = QStringLiteral("Directory changed while being read: %1").arg(relative);
        return false;
    }
    return true;
}
#endif

}

namespace SharedSnapshot {

bool linkVerifiedFile(const QString &sourceRoot, const QString &sourceName,
                      const QString &targetRoot, const QString &targetPath,
                      const QByteArray &expectedHash, QString *error)
{
    if (!error)
        return false;
    error->clear();
    if (!QDir::isAbsolutePath(sourceRoot) || !QDir::isAbsolutePath(targetRoot)
        || !safeRelativePath(sourceName) || sourceName.contains(QLatin1Char('/'))
        || !safeRelativePath(targetPath)) {
        *error = QStringLiteral("Invalid downloaded file or path.");
        return false;
    }
#ifdef Q_OS_UNIX
    if (!copyVerifiedFile(sourceRoot, sourceName, expectedHash, nullptr, error))
        return false;
    const int source = ::open(QFile::encodeName(sourceRoot).constData(),
                              O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int parent = ::open(QFile::encodeName(targetRoot).constData(),
                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (source < 0 || parent < 0) {
        if (source >= 0)
            ::close(source);
        if (parent >= 0)
            ::close(parent);
        *error = QStringLiteral("Cannot open the shared or recovery folder safely.");
        return false;
    }
    const QStringList segments = targetPath.split(QLatin1Char('/'));
    for (int i = 0; i + 1 < segments.size(); ++i) {
        const int next = ::openat(parent, QFile::encodeName(segments.at(i)).constData(),
                                  O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        ::close(parent);
        parent = next;
        if (parent < 0) {
            ::close(source);
            *error = QStringLiteral("Cannot open the file's parent folder safely.");
            return false;
        }
    }
    const QByteArray sourceBytes = QFile::encodeName(sourceName);
    const QByteArray targetBytes = QFile::encodeName(segments.last());
    const int sourceFile = ::openat(source, sourceBytes.constData(),
                                    O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    struct stat expected;
    struct stat actual;
    const bool valid = sourceFile >= 0 && ::fstat(sourceFile, &expected) == 0
        && S_ISREG(expected.st_mode);
    bool linked = valid && ::linkat(source, sourceBytes.constData(),
                                    parent, targetBytes.constData(), 0) == 0;
    int publicationError = linked ? 0 : errno;
    if (valid && !linked && errno == EXDEV) {
#if defined(O_TMPFILE) && defined(AT_EMPTY_PATH)
        const int temporary = ::openat(parent, ".", O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
        if (temporary >= 0) {
            QFile output;
            if (output.open(temporary, QIODevice::WriteOnly, QFileDevice::DontCloseHandle)
                && copyVerifiedFile(sourceRoot, sourceName, expectedHash, &output, error)
                && output.flush() && ::fsync(temporary) == 0
                && ::fstat(temporary, &expected) == 0) {
                linked = ::linkat(temporary, "", parent, targetBytes.constData(),
                                  AT_EMPTY_PATH) == 0;
                if (!linked && (errno == ENOENT || errno == EPERM)) {
                    const QByteArray descriptor = QByteArray("/proc/self/fd/")
                        + QByteArray::number(temporary);
                    linked = ::linkat(AT_FDCWD, descriptor.constData(), parent,
                                      targetBytes.constData(), AT_SYMLINK_FOLLOW) == 0;
                }
            }
            publicationError = linked ? 0 : errno;
            output.close();
            ::close(temporary);
        } else {
            publicationError = errno;
        }
#endif
    }
    const bool matching = linked
        && ::fstatat(parent, targetBytes.constData(), &actual, AT_SYMLINK_NOFOLLOW) == 0
        && S_ISREG(actual.st_mode) && actual.st_dev == expected.st_dev
        && actual.st_ino == expected.st_ino && ::fsync(parent) == 0;
    if (sourceFile >= 0)
        ::close(sourceFile);
    ::close(source);
    ::close(parent);
    if (!matching) {
        if (error->isEmpty())
            *error = publicationError
                ? QStringLiteral("Cannot safely publish the downloaded file (system error %1).")
                    .arg(publicationError)
                : QStringLiteral("Cannot verify or persist the published file.");
        return false;
    }
    return copyVerifiedFile(targetRoot, targetPath, expectedHash, nullptr, error);
#else
    *error = QStringLiteral("Safe shared file publication is unavailable on this platform.");
    return false;
#endif
}

ReplaceResult replaceUnchangedFile(const QString &sourceRoot, const QString &sourceName,
                                   const QString &targetRoot, const QString &targetName,
                                   const QByteArray &oldHash, const QByteArray &newHash,
                                   QString *error)
{
    if (!error)
        return ReplaceResult::Error;
    error->clear();
    if (!QDir::isAbsolutePath(targetRoot) || !safeRelativePath(targetName)
        || targetName.contains(QLatin1Char('/'))) {
        *error = QStringLiteral("Invalid opened file path.");
        return ReplaceResult::Error;
    }
#ifdef Q_OS_UNIX
    const QString stagingName = QStringLiteral(".aurooo-refresh-")
        + QUuid::createUuid().toString().mid(1, 36);
    if (!linkVerifiedFile(sourceRoot, sourceName, targetRoot, stagingName, newHash, error))
        return ReplaceResult::Error;
    const int parent = ::open(QFile::encodeName(targetRoot).constData(),
                              O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (parent < 0) {
        *error = QStringLiteral("Cannot open the opened file's folder safely.");
        return ReplaceResult::Error;
    }
    const QByteArray target = QFile::encodeName(targetName);
    const QByteArray staging = QFile::encodeName(stagingName);
    QByteArray currentHash;
    if (!hashVerifiedFile(targetRoot, targetName, &currentHash, error)) {
        ::unlinkat(parent, staging.constData(), 0);
        ::close(parent);
        return ReplaceResult::Error;
    }
    if (currentHash != oldHash) {
        ::unlinkat(parent, staging.constData(), 0);
        ::close(parent);
        return ReplaceResult::Changed;
    }
    struct stat expected;
    struct stat staged;
    const bool ready = ::fstatat(parent, target.constData(), &expected, AT_SYMLINK_NOFOLLOW) == 0
        && S_ISREG(expected.st_mode)
        && ::fstatat(parent, staging.constData(), &staged, AT_SYMLINK_NOFOLLOW) == 0
        && S_ISREG(staged.st_mode);
    if (!ready || ::syscall(SYS_renameat2, parent, target.constData(), parent,
                            staging.constData(), RENAME_EXCHANGE) != 0) {
        ::unlinkat(parent, staging.constData(), 0);
        ::close(parent);
        *error = QStringLiteral("Cannot safely replace the opened file.");
        return ReplaceResult::Error;
    }
    struct stat oldFile;
    struct stat newFile;
    const bool identitiesMatch =
        ::fstatat(parent, staging.constData(), &oldFile, AT_SYMLINK_NOFOLLOW) == 0
        && oldFile.st_dev == expected.st_dev && oldFile.st_ino == expected.st_ino
        && ::fstatat(parent, target.constData(), &newFile, AT_SYMLINK_NOFOLLOW) == 0
        && newFile.st_dev == staged.st_dev && newFile.st_ino == staged.st_ino;
    QByteArray replacedHash;
    QByteArray publishedHash;
    const bool unchanged = identitiesMatch
        && hashVerifiedFile(targetRoot, stagingName, &replacedHash, error)
        && replacedHash == oldHash
        && hashVerifiedFile(targetRoot, targetName, &publishedHash, error)
        && publishedHash == newHash;
    if (!unchanged) {
        struct stat check;
        const bool currentIsStaged =
            ::fstatat(parent, target.constData(), &check, AT_SYMLINK_NOFOLLOW) == 0
            && check.st_dev == staged.st_dev && check.st_ino == staged.st_ino;
        if (currentIsStaged
            && ::syscall(SYS_renameat2, parent, target.constData(), parent,
                         staging.constData(), RENAME_EXCHANGE) == 0) {
            ::unlinkat(parent, staging.constData(), 0);
            ::fsync(parent);
            ::close(parent);
            error->clear();
            return ReplaceResult::Changed;
        }
        ::fsync(parent);
        ::close(parent);
        *error = QStringLiteral("The opened file changed during replacement; review the saved copy: %1")
                     .arg(QDir(targetRoot).filePath(stagingName));
        return ReplaceResult::Error;
    }
    const bool durable = ::fsync(parent) == 0;
    const bool removed = ::unlinkat(parent, staging.constData(), 0) == 0;
    const bool cleanupDurable = removed && ::fsync(parent) == 0;
    ::close(parent);
    if (!durable || !cleanupDurable) {
        *error = QStringLiteral("Could not safely finish replacing the opened file.");
        return ReplaceResult::Error;
    }
    return ReplaceResult::Replaced;
#else
    Q_UNUSED(sourceRoot)
    Q_UNUSED(sourceName)
    Q_UNUSED(oldHash)
    Q_UNUSED(newHash)
    *error = QStringLiteral("Safe opened file replacement is unavailable on this platform.");
    return ReplaceResult::Error;
#endif
}

bool isFileAbsent(const QString &root, const QString &relativePath, QString *error)
{
    if (!error)
        return false;
    error->clear();
    if (!QDir::isAbsolutePath(root) || !safeRelativePath(relativePath)) {
        *error = QStringLiteral("Invalid shared file path.");
        return false;
    }
#ifdef Q_OS_UNIX
    int parent = ::open(QFile::encodeName(root).constData(),
                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (parent < 0) {
        *error = QStringLiteral("Cannot open the shared sync folder.");
        return false;
    }
    const QStringList segments = relativePath.split(QLatin1Char('/'));
    for (int i = 0; i + 1 < segments.size(); ++i) {
        const int next = ::openat(parent, QFile::encodeName(segments.at(i)).constData(),
                                  O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        const int failure = errno;
        ::close(parent);
        if (next < 0) {
            if (failure == ENOENT)
                return true;
            *error = QStringLiteral("Cannot inspect the file's parent folder safely.");
            return false;
        }
        parent = next;
    }
    bool absent = true;
    for (const QString &name : {segments.last(), segments.last() + placeholderSuffix}) {
        struct stat entry;
        if (::fstatat(parent, QFile::encodeName(name).constData(), &entry,
                      AT_SYMLINK_NOFOLLOW) == 0) {
            absent = false;
            *error = QStringLiteral("The local file appeared after review.");
            break;
        }
        if (errno != ENOENT) {
            absent = false;
            *error = QStringLiteral("Cannot verify that the local file is absent.");
            break;
        }
    }
    ::close(parent);
    return absent;
#else
    *error = QStringLiteral("Safe shared file access is unavailable on this platform.");
    return false;
#endif
}

static bool readVerifiedFile(const QString &root, const QString &relativePath,
                             const QByteArray &expectedHash, QIODevice *output,
                             QByteArray *hash, QString *error)
{
    if (!error)
        return false;
    error->clear();
    if (!QDir::isAbsolutePath(root) || !safeRelativePath(relativePath)
        || (expectedHash.isEmpty() && !hash) || (output && !output->isWritable())) {
        *error = QStringLiteral("Invalid file path or output.");
        return false;
    }
#ifdef Q_OS_UNIX
    int parent = ::open(QFile::encodeName(root).constData(),
                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (parent < 0) {
        *error = QStringLiteral("Cannot open the shared sync folder.");
        return false;
    }
    struct stat rootStat;
    if (::fstat(parent, &rootStat) != 0) {
        ::close(parent);
        *error = QStringLiteral("Cannot inspect the shared sync folder.");
        return false;
    }
    const QStringList segments = relativePath.split(QLatin1Char('/'));
    for (int i = 0; i + 1 < segments.size(); ++i) {
        const int next = ::openat(parent, QFile::encodeName(segments.at(i)).constData(),
                                  O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        ::close(parent);
        if (next < 0) {
            *error = QStringLiteral("Cannot open the file's parent folder safely.");
            return false;
        }
        parent = next;
    }
    const QByteArray name = QFile::encodeName(segments.last());
    const int fd = ::openat(parent, name.constData(),
                            O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    struct stat before;
    QFile input;
    if (fd < 0 || ::fstat(fd, &before) != 0 || !S_ISREG(before.st_mode)
        || !input.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
        if (fd >= 0)
            ::close(fd);
        ::close(parent);
        *error = QStringLiteral("Cannot open the file safely.");
        return false;
    }
    QCryptographicHash digest(QCryptographicHash::Sha256);
    bool copied = true;
    while (!input.atEnd()) {
        const QByteArray chunk = input.read(65536);
        if (chunk.isEmpty() || (output && output->write(chunk) != chunk.size())) {
            copied = false;
            break;
        }
        digest.addData(chunk);
    }
    struct stat after;
    struct stat current;
    bool unchanged = ::fstat(input.handle(), &after) == 0
        && ::fstatat(parent, name.constData(), &current, AT_SYMLINK_NOFOLLOW) == 0
        && S_ISREG(current.st_mode) && sameFileState(before, after)
        && sameFileState(before, current);
    ::close(parent);
    int verify = ::open(QFile::encodeName(root).constData(),
                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat verifyRoot;
    if (verify < 0 || ::fstat(verify, &verifyRoot) != 0
        || verifyRoot.st_dev != rootStat.st_dev || verifyRoot.st_ino != rootStat.st_ino) {
        unchanged = false;
    } else {
        for (int i = 0; i + 1 < segments.size(); ++i) {
            const int next = ::openat(verify, QFile::encodeName(segments.at(i)).constData(),
                                      O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            ::close(verify);
            verify = next;
            if (verify < 0) {
                unchanged = false;
                break;
            }
        }
        if (verify >= 0
            && (::fstatat(verify, name.constData(), &current, AT_SYMLINK_NOFOLLOW) != 0
                || !S_ISREG(current.st_mode) || !sameFileState(before, current)))
            unchanged = false;
    }
    if (verify >= 0)
        ::close(verify);
    const QByteArray actualHash = digest.result().toHex();
    if (!copied || input.error() != QFileDevice::NoError || !unchanged
        || (!expectedHash.isEmpty() && actualHash != expectedHash)) {
        *error = QStringLiteral("The file changed or could not be copied safely.");
        return false;
    }
    if (hash)
        *hash = actualHash;
    return true;
#else
    *error = QStringLiteral("Safe shared file access is unavailable on this platform.");
    return false;
#endif
}

bool copyVerifiedFile(const QString &root, const QString &relativePath,
                      const QByteArray &expectedHash, QIODevice *output, QString *error)
{
    return readVerifiedFile(root, relativePath, expectedHash, output, nullptr, error);
}

bool hashVerifiedFile(const QString &root, const QString &relativePath,
                      QByteArray *hash, QString *error)
{
    if (!hash)
        return false;
    hash->clear();
    return readVerifiedFile(root, relativePath, QByteArray(), nullptr, hash, error);
}

static bool openSharedRecoveryDirectory(const QString &root, bool create,
                                        QString *directory, int *descriptor, QString *error)
{
    if (!directory || !descriptor || !error)
        return false;
    directory->clear();
    *descriptor = -1;
    error->clear();
    if (!QDir::isAbsolutePath(root)) {
        *error = QStringLiteral("Invalid shared sync folder.");
        return false;
    }
#ifdef Q_OS_UNIX
    const int rootFd = ::open(QFile::encodeName(root).constData(),
                              O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    const int parent = rootFd < 0 ? -1
        : ::openat(rootFd, "..", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (rootFd >= 0)
        ::close(rootFd);
    if (parent < 0) {
        *error = QStringLiteral("Cannot open the shared recovery parent safely.");
        return false;
    }
    const char name[] = ".AuroOo-recovery";
    bool created = false;
    if (create) {
        created = ::mkdirat(parent, name, 0700) == 0;
        if (!created && errno != EEXIST) {
            ::close(parent);
            *error = QStringLiteral("Cannot create the shared recovery folder.");
            return false;
        }
    }
    const int recovery = ::openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (recovery < 0 && !create && errno == ENOENT) {
        ::close(parent);
        return true;
    }
    struct stat info;
    struct stat parentInfo;
    struct stat pathParentInfo;
    struct stat pathInfo;
    const QString parentPath = QFileInfo(root).absolutePath();
    const QString recoveryPath = QDir(parentPath).filePath(QString::fromLatin1(name));
    const int pathParent = ::open(QFile::encodeName(parentPath).constData(),
                                  O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    const int pathRecovery = pathParent < 0 ? -1
        : ::openat(pathParent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    const bool safe = recovery >= 0 && pathParent >= 0 && pathRecovery >= 0
        && ::fstat(recovery, &info) == 0 && S_ISDIR(info.st_mode)
        && info.st_uid == ::geteuid() && (info.st_mode & 0077) == 0
        && ::fstat(parent, &parentInfo) == 0 && ::fstat(pathParent, &pathParentInfo) == 0
        && parentInfo.st_dev == pathParentInfo.st_dev && parentInfo.st_ino == pathParentInfo.st_ino
        && ::fstat(pathRecovery, &pathInfo) == 0
        && info.st_dev == pathInfo.st_dev && info.st_ino == pathInfo.st_ino
        && (!created || ::fsync(parent) == 0);
    if (pathRecovery >= 0)
        ::close(pathRecovery);
    if (pathParent >= 0)
        ::close(pathParent);
    ::close(parent);
    if (!safe) {
        if (recovery >= 0)
            ::close(recovery);
        *error = QStringLiteral("The shared recovery folder is missing or unsafe.");
        return false;
    }
    *directory = recoveryPath;
    *descriptor = recovery;
    return true;
#else
    Q_UNUSED(create)
    *error = QStringLiteral("Shared file recovery is unavailable on this platform.");
    return false;
#endif
}

bool sharedRecoveryDirectory(const QString &root, bool create,
                             QString *directory, QString *error)
{
    int descriptor = -1;
    const bool ok = openSharedRecoveryDirectory(root, create, directory, &descriptor, error);
#ifdef Q_OS_UNIX
    if (descriptor >= 0)
        ::close(descriptor);
#endif
    return ok;
}

bool quarantineFile(const QString &root, const QString &relativePath,
                    const QByteArray &expectedHash, const QString &backupDirectory,
                    const QString &backupName, QString *error)
{
    if (!error)
        return false;
    error->clear();
    if (!QDir::isAbsolutePath(backupDirectory) || !safeRelativePath(backupName)
        || backupName.contains(QLatin1Char('/'))) {
        *error = QStringLiteral("Invalid recovery file path.");
        return false;
    }
#ifdef Q_OS_UNIX
    if (!copyVerifiedFile(root, relativePath, expectedHash, nullptr, error))
        return false;
    int parent = ::open(QFile::encodeName(root).constData(),
                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (parent < 0) {
        *error = QStringLiteral("Cannot open the shared sync folder.");
        return false;
    }
    const QStringList segments = relativePath.split(QLatin1Char('/'));
    for (int i = 0; i + 1 < segments.size(); ++i) {
        const int next = ::openat(parent, QFile::encodeName(segments.at(i)).constData(),
                                  O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        ::close(parent);
        if (next < 0) {
            *error = QStringLiteral("Cannot open the file's parent folder safely.");
            return false;
        }
        parent = next;
    }
    const int backup = ::open(QFile::encodeName(backupDirectory).constData(),
                              O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (backup < 0) {
        ::close(parent);
        *error = QStringLiteral("Cannot open the recovery folder safely.");
        return false;
    }
    const QByteArray source = QFile::encodeName(segments.last());
    const QByteArray target = QFile::encodeName(backupName);
    struct stat existing;
    if (::fstatat(backup, target.constData(), &existing, AT_SYMLINK_NOFOLLOW) == 0
        || errno != ENOENT) {
        ::close(backup);
        ::close(parent);
        *error = QStringLiteral("The recovery file already exists or cannot be inspected safely.");
        return false;
    }
    int destination = backup;
    QString destinationPath = backupDirectory;
    bool moved = ::syscall(SYS_renameat2, parent, source.constData(),
                           backup, target.constData(), RENAME_NOREPLACE) == 0;
    if (!moved && errno == EXDEV) {
        if (!openSharedRecoveryDirectory(root, true, &destinationPath, &destination, error)) {
            ::close(backup);
            ::close(parent);
            return false;
        }
        if (destination >= 0) {
            moved = ::syscall(SYS_renameat2, parent, source.constData(), destination,
                              target.constData(), RENAME_NOREPLACE) == 0;
        }
    }
    const bool durable = moved && ::fsync(parent) == 0 && ::fsync(destination) == 0;
    if (destination >= 0 && destination != backup)
        ::close(destination);
    ::close(backup);
    ::close(parent);
    if (!moved) {
        *error = QStringLiteral("Cannot move the file to recovery without overwriting.");
        return false;
    }
    if (!durable || !copyVerifiedFile(destinationPath, backupName, expectedHash, nullptr, error)) {
        *error = QStringLiteral("The moved file needs review in the recovery folder: %1")
                     .arg(QDir(destinationPath).filePath(backupName));
        return false;
    }
    return true;
#else
    Q_UNUSED(root)
    Q_UNUSED(relativePath)
    Q_UNUSED(expectedHash)
    *error = QStringLiteral("Safe shared file recovery is unavailable on this platform.");
    return false;
#endif
}

bool quarantineDirectory(const QString &root, const QString &relativePath,
                         const QString &backupName, QString *error)
{
    if (!error)
        return false;
    error->clear();
    if (!QDir::isAbsolutePath(root) || !safeRelativePath(relativePath)
        || !safeRelativePath(backupName) || backupName.contains(QLatin1Char('/'))) {
        *error = QStringLiteral("Invalid recovery folder path.");
        return false;
    }
#ifdef Q_OS_UNIX
    int parent = ::open(QFile::encodeName(root).constData(),
                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (parent < 0) {
        *error = QStringLiteral("Cannot open the shared sync folder.");
        return false;
    }
    const QStringList segments = relativePath.split(QLatin1Char('/'));
    for (int i = 0; i + 1 < segments.size(); ++i) {
        const int next = ::openat(parent, QFile::encodeName(segments.at(i)).constData(),
                                  O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        ::close(parent);
        if (next < 0) {
            *error = QStringLiteral("Cannot open the folder's parent safely.");
            return false;
        }
        parent = next;
    }
    QString recoveryPath;
    int recovery = -1;
    if (!openSharedRecoveryDirectory(root, true, &recoveryPath, &recovery, error)) {
        ::close(parent);
        return false;
    }
    const QByteArray source = QFile::encodeName(segments.last());
    const QByteArray target = QFile::encodeName(backupName);
    struct stat before;
    const bool expected = ::fstatat(parent, source.constData(), &before, AT_SYMLINK_NOFOLLOW) == 0
        && S_ISDIR(before.st_mode);
    const bool moved = expected && ::syscall(SYS_renameat2, parent, source.constData(),
                                             recovery, target.constData(), RENAME_NOREPLACE) == 0;
    struct stat after;
    const bool verified = moved
        && ::fstatat(recovery, target.constData(), &after, AT_SYMLINK_NOFOLLOW) == 0
        && after.st_dev == before.st_dev && after.st_ino == before.st_ino
        && ::fsync(parent) == 0 && ::fsync(recovery) == 0;
    ::close(recovery);
    ::close(parent);
    if (!verified) {
        *error = moved
            ? QStringLiteral("The moved folder needs review in the recovery folder: %1")
                  .arg(QDir(recoveryPath).filePath(backupName))
            : QStringLiteral("Cannot move the folder to recovery without overwriting.");
    }
    return verified;
#else
    *error = QStringLiteral("Safe shared folder recovery is unavailable on this platform.");
    return false;
#endif
}

bool moveToSibling(const QString &root, const QString &source, const QString &target,
                   bool directory, QString *error)
{
    if (!error)
        return false;
    error->clear();
    const int sourceSeparator = source.lastIndexOf(QLatin1Char('/'));
    const int targetSeparator = target.lastIndexOf(QLatin1Char('/'));
    if (!QDir::isAbsolutePath(root) || !safeRelativePath(source)
        || !safeRelativePath(target)
        || source.left(sourceSeparator + 1) != target.left(targetSeparator + 1)) {
        *error = QStringLiteral("Invalid conflict destination.");
        return false;
    }
#ifdef Q_OS_UNIX
    int parent = ::open(QFile::encodeName(root).constData(),
                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (parent < 0) {
        *error = QStringLiteral("Cannot open the shared sync folder.");
        return false;
    }
    const QStringList segments = source.split(QLatin1Char('/'));
    for (int i = 0; i + 1 < segments.size(); ++i) {
        const int next = ::openat(parent, QFile::encodeName(segments.at(i)).constData(),
                                  O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        ::close(parent);
        if (next < 0) {
            *error = QStringLiteral("Cannot open a parent folder safely.");
            return false;
        }
        parent = next;
    }
    const QByteArray oldName = QFile::encodeName(segments.last());
    const QByteArray newName = QFile::encodeName(target.mid(targetSeparator + 1));
    struct stat before;
    const bool expected = ::fstatat(parent, oldName.constData(), &before, AT_SYMLINK_NOFOLLOW) == 0
        && (directory ? S_ISDIR(before.st_mode) : S_ISREG(before.st_mode));
    const bool moved = expected && ::syscall(SYS_renameat2, parent, oldName.constData(),
                                             parent, newName.constData(), RENAME_NOREPLACE) == 0;
    struct stat after;
    const bool verified = moved
        && ::fstatat(parent, newName.constData(), &after, AT_SYMLINK_NOFOLLOW) == 0
        && after.st_dev == before.st_dev && after.st_ino == before.st_ino
        && ::fsync(parent) == 0;
    ::close(parent);
    if (!verified)
        *error = QStringLiteral("Cannot safely move the conflicting item without overwriting.");
    return verified;
#else
    Q_UNUSED(directory)
    *error = QStringLiteral("Safe conflict renaming is unavailable on this platform.");
    return false;
#endif
}

bool containsDirectory(const QString &root, const QString &relativePath, QString *error)
{
    if (!error)
        return false;
    error->clear();
    if (!QDir::isAbsolutePath(root) || !safeRelativePath(relativePath)) {
        *error = QStringLiteral("Invalid shared folder path.");
        return false;
    }
#ifdef Q_OS_UNIX
    int current = ::open(QFile::encodeName(root).constData(),
                         O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (current < 0) {
        *error = QStringLiteral("Cannot open the shared sync folder.");
        return false;
    }
    for (const QString &segment : relativePath.split(QLatin1Char('/'))) {
        const int next = ::openat(current, QFile::encodeName(segment).constData(),
                                  O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        ::close(current);
        if (next < 0) {
            *error = QStringLiteral("The shared folder changed or cannot be opened safely.");
            return false;
        }
        current = next;
    }
    ::close(current);
    return true;
#else
    *error = QStringLiteral("Safe shared folder access is unavailable on this platform.");
    return false;
#endif
}

bool resolvePlaceholder(const QString &root, const QString &account,
                        const QString &localPath, QString *remotePath,
                        QByteArray *hash, QString *error)
{
    if (!remotePath || !hash || !error)
        return false;
    remotePath->clear();
    hash->clear();
    error->clear();
    if (!QDir::isAbsolutePath(root) || !QDir::isAbsolutePath(localPath)
        || account.isEmpty()) {
        *error = QStringLiteral("Invalid placeholder path or account.");
        return false;
    }
    const QString relative = QDir(root).relativeFilePath(localPath);
    if (!safeRelativePath(relative) || !relative.endsWith(placeholderSuffix)) {
        *error = QStringLiteral("The file is not a placeholder in the shared folder.");
        return false;
    }
    QString path = relative;
    path.chop(placeholderSuffix.size());
    if (!safeRelativePath(path)) {
        *error = QStringLiteral("Invalid placeholder path.");
        return false;
    }
#ifdef Q_OS_UNIX
    int parent = ::open(QFile::encodeName(root).constData(),
                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (parent < 0) {
        *error = QStringLiteral("Cannot open the shared sync folder.");
        return false;
    }
    const QStringList segments = relative.split(QLatin1Char('/'));
    for (int i = 0; i + 1 < segments.size(); ++i) {
        const int next = ::openat(parent, QFile::encodeName(segments.at(i)).constData(),
                                  O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        ::close(parent);
        if (next < 0) {
            *error = QStringLiteral("Cannot open the placeholder parent folder safely.");
            return false;
        }
        parent = next;
    }
    const int fd = ::openat(parent, QFile::encodeName(segments.last()).constData(),
                            O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    ::close(parent);
    if (fd < 0) {
        *error = QStringLiteral("Cannot open the placeholder safely.");
        return false;
    }
    struct stat before;
    QFile file;
    if (::fstat(fd, &before) != 0 || !S_ISREG(before.st_mode)
        || before.st_size < 0 || before.st_size > 16384
        || !file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
        ::close(fd);
        *error = QStringLiteral("The placeholder is not a valid regular file.");
        return false;
    }
    const QByteArray content = file.readAll();
    struct stat after;
    if (file.error() != QFileDevice::NoError
        || ::fstat(file.handle(), &after) != 0
        || !sameFileState(before, after)) {
        *error = QStringLiteral("The placeholder changed while being read.");
        return false;
    }
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(
        content.mid(placeholderMagic.size()), &parseError);
    const QJsonObject data = document.object();
    if (!content.startsWith(placeholderMagic)
        || parseError.error != QJsonParseError::NoError || !document.isObject()
        || data.value(QStringLiteral("format")).toString()
               != QStringLiteral("aurooo-placeholder-v1")
        || data.value(QStringLiteral("account")).toString() != account
        || data.value(QStringLiteral("path")).toString() != path) {
        *error = QStringLiteral("The placeholder does not belong to this account or path.");
        return false;
    }
    *remotePath = path;
    *hash = QCryptographicHash::hash(content, QCryptographicHash::Sha256).toHex();
    return true;
#else
    *error = QStringLiteral("Safe placeholder reading is unavailable on this platform.");
    return false;
#endif
}

bool createDirectory(const QString &root, const QString &relativePath, QString *error)
{
    if (!error)
        return false;
    error->clear();
    if (!QDir::isAbsolutePath(root) || !safeRelativePath(relativePath)) {
        *error = QStringLiteral("Invalid shared folder path.");
        return false;
    }
#ifdef Q_OS_UNIX
    int parent = ::open(QFile::encodeName(root).constData(),
                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (parent < 0) {
        *error = QStringLiteral("Cannot open the shared sync folder.");
        return false;
    }
    const QStringList segments = relativePath.split(QLatin1Char('/'));
    for (int i = 0; i + 1 < segments.size(); ++i) {
        const int next = ::openat(parent, QFile::encodeName(segments.at(i)).constData(),
                                  O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        ::close(parent);
        if (next < 0) {
            *error = QStringLiteral("Cannot open a parent folder safely.");
            return false;
        }
        parent = next;
    }
    const QByteArray name = QFile::encodeName(segments.last());
    bool ok = ::mkdirat(parent, name.constData(), 0700) == 0;
    if (ok && ::fsync(parent) != 0)
        ok = false;
    ::close(parent);
    if (!ok)
        *error = QStringLiteral("Cannot create the shared folder; it may already exist.");
    return ok;
#else
    *error = QStringLiteral("Safe shared folder creation is unavailable on this platform.");
    return false;
#endif
}

bool createPlaceholder(const QString &root, const QString &account,
                       const QString &relativePath, const QString &stagingDirectory,
                       QByteArray *hash, QString *error)
{
    if (!hash || !error)
        return false;
    error->clear();
    hash->clear();
    if (!QDir::isAbsolutePath(root) || !QDir::isAbsolutePath(stagingDirectory) || account.isEmpty()
        || !safeRelativePath(relativePath)) {
        *error = QStringLiteral("Invalid placeholder path or account.");
        return false;
    }
    QJsonObject data;
    data.insert(QStringLiteral("format"), QStringLiteral("aurooo-placeholder-v1"));
    data.insert(QStringLiteral("account"), account);
    data.insert(QStringLiteral("path"), relativePath);
    const QByteArray content = placeholderMagic
        + QJsonDocument(data).toJson(QJsonDocument::Compact);
    if (content.size() > 16384) {
        *error = QStringLiteral("Placeholder metadata is too large.");
        return false;
    }
#ifdef Q_OS_UNIX
    QTemporaryFile staged(QDir(stagingDirectory).filePath(QStringLiteral("placeholder-XXXXXX")));
    if (!staged.open() || staged.write(content) != content.size()
        || !staged.flush() || ::fsync(staged.handle()) != 0) {
        *error = QStringLiteral("Cannot safely create the placeholder; it may already exist.");
        return false;
    }
    const QByteArray digest = QCryptographicHash::hash(content, QCryptographicHash::Sha256).toHex();
    if (!linkVerifiedFile(stagingDirectory, QFileInfo(staged.fileName()).fileName(), root,
                          relativePath + placeholderSuffix, digest, error))
        return false;
    *hash = digest;
    return true;
#else
    *error = QStringLiteral("Safe placeholder creation is unavailable on this platform.");
    return false;
#endif
}

bool scanWatched(const QString &root, const QString &account, int watchFd,
                 QMap<int, QString> *watches, bool *watching,
                 QMap<QString, SyncPlanner::Local> *files,
                 QSet<QString> *directories, QString *error,
                 QMap<int, QSet<QString>> *fileWatches)
{
    if (!error)
        return false;
    if (root.isEmpty() || !QDir::isAbsolutePath(root) || account.isEmpty()
        || (watchFd >= 0 && (!watches || !watching))
        || !files || !directories) {
        *error = QStringLiteral("Invalid sync folder or account.");
        return false;
    }
    QMap<QString, SyncPlanner::Local> foundFiles;
    QSet<QString> foundDirectories;
    error->clear();
#ifdef Q_OS_UNIX
    WatchContext watch{watchFd, watches, watching, fileWatches};
    const int rootFd = ::open(QFile::encodeName(root).constData(),
                              O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (rootFd < 0) {
        *error = QStringLiteral("Cannot open the shared sync folder.");
        return false;
    }
    struct stat openedRoot;
    const bool opened = ::fstat(rootFd, &openedRoot) == 0;
    const bool scanned = opened && scanDirectoryFd(rootFd, QString(), account,
                                                    &foundFiles, &foundDirectories, error,
                                                    watchFd >= 0 ? &watch : nullptr);
    struct stat currentRoot;
    const bool sameRoot = opened
        && ::lstat(QFile::encodeName(root).constData(), &currentRoot) == 0
        && S_ISDIR(currentRoot.st_mode) && openedRoot.st_dev == currentRoot.st_dev
        && openedRoot.st_ino == currentRoot.st_ino;
    ::close(rootFd);
    if (!scanned || !sameRoot) {
        if (error->isEmpty())
            *error = QStringLiteral("The shared sync folder changed while being read.");
        return false;
    }
#else
    if (watching)
        *watching = false;
    if (!scanDirectory(root, QString(), account,
                       &foundFiles, &foundDirectories, error))
        return false;
#endif
    for (auto it = foundFiles.cbegin(); it != foundFiles.cend(); ++it) {
        if (foundDirectories.contains(it.key())) {
            *error = QStringLiteral("Conflicting local names: %1").arg(it.key());
            return false;
        }
    }
    *files = foundFiles;
    *directories = foundDirectories;
    return true;
}

bool scan(const QString &root, const QString &account,
          QMap<QString, SyncPlanner::Local> *files,
          QSet<QString> *directories, QString *error)
{
    return scanWatched(root, account, -1, nullptr, nullptr, files, directories, error);
}

bool scanChanged(const QString &root, const QString &account, int watchFd,
                 QMap<int, QString> *watches, bool *watching,
                 const QSet<QString> &paths, QMap<QString, SyncPlanner::Local> *files,
                 QSet<QString> *directories, QString *error,
                 QMap<int, QSet<QString>> *fileWatches)
{
    if (!error || !files || !directories || !watches || !watching || watchFd < 0
        || !QDir::isAbsolutePath(root) || account.isEmpty())
        return false;
    error->clear();
#ifdef Q_OS_UNIX
    QMap<QString, QSet<QByteArray>> grouped;
    QSet<QString> affected;
    for (const QString &path : paths) {
        if (!safeRelativePath(path)) {
            *error = QStringLiteral("Invalid changed sync path.");
            return false;
        }
        bool covered = false;
        int slash = path.lastIndexOf(QLatin1Char('/'));
        while (slash >= 0) {
            if (paths.contains(path.left(slash))) {
                covered = true;
                break;
            }
            slash = path.lastIndexOf(QLatin1Char('/'), slash - 1);
        }
        if (covered)
            continue;
        slash = path.lastIndexOf(QLatin1Char('/'));
        const QString parent = slash < 0 ? QString() : path.left(slash);
        const QString name = slash < 0 ? path : path.mid(slash + 1);
        const bool hasBase = name.endsWith(placeholderSuffix)
            && name.size() > placeholderSuffix.size();
        QString base = path;
        if (hasBase)
            base.chop(placeholderSuffix.size());
        if (!safeRelativePath(base)) {
            *error = QStringLiteral("Invalid changed sync path.");
            return false;
        }
        affected.insert(base);
        affected.insert(path);
        const QString baseName = hasBase
            ? name.left(name.size() - placeholderSuffix.size()) : name;
        grouped[parent].insert(QFile::encodeName(baseName));
        grouped[parent].insert(QFile::encodeName(baseName + placeholderSuffix));
        if (name.endsWith(placeholderSuffix))
            grouped[parent].insert(QFile::encodeName(name + placeholderSuffix));
    }
    QMap<QString, SyncPlanner::Local> resultFiles = *files;
    QSet<QString> resultDirectories = *directories;
    for (const QString &path : affected) {
        const QString prefix = path + QLatin1Char('/');
        for (auto it = resultFiles.begin(); it != resultFiles.end();) {
            if (it.key() == path || it.key().startsWith(prefix))
                it = resultFiles.erase(it);
            else
                ++it;
        }
        for (auto it = resultDirectories.begin(); it != resultDirectories.end();) {
            if (*it == path || it->startsWith(prefix))
                it = resultDirectories.erase(it);
            else
                ++it;
        }
    }
    const int rootFd = ::open(QFile::encodeName(root).constData(),
                              O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (rootFd < 0) {
        *error = QStringLiteral("Cannot open the shared sync folder.");
        return false;
    }
    struct stat openedRoot;
    bool ok = ::fstat(rootFd, &openedRoot) == 0;
    WatchContext watch{watchFd, watches, watching, fileWatches};
    for (auto group = grouped.cbegin(); ok && group != grouped.cend(); ++group) {
        int parent = ::dup(rootFd);
        if (parent < 0) {
            ok = false;
            break;
        }
        if (!group.key().isEmpty()) {
            for (const QString &part : group.key().split(QLatin1Char('/'))) {
                const int next = ::openat(parent, QFile::encodeName(part).constData(),
                                          O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                ::close(parent);
                parent = next;
                if (parent < 0)
                    break;
            }
        }
        if (parent < 0) {
            ok = false;
            break;
        }
        QMap<QString, SyncPlanner::Local> foundFiles;
        QSet<QString> foundDirectories;
        ok = scanDirectoryFd(parent, group.key(), account, &foundFiles, &foundDirectories,
                             error, &watch, &group.value());
        ::close(parent);
        if (!ok)
            break;
        for (auto it = foundFiles.cbegin(); it != foundFiles.cend(); ++it) {
            bool selected = false;
            for (const QString &path : affected)
                selected = selected || it.key() == path || it.key().startsWith(path + QLatin1Char('/'));
            if (selected) {
                if (resultDirectories.contains(it.key())) {
                    *error = QStringLiteral("Conflicting local names: %1").arg(it.key());
                    ok = false;
                    break;
                }
                resultFiles.insert(it.key(), it.value());
            }
        }
        for (const QString &path : foundDirectories) {
            bool selected = false;
            for (const QString &item : affected)
                selected = selected || path == item || path.startsWith(item + QLatin1Char('/'));
            if (selected) {
                if (resultFiles.contains(path)) {
                    *error = QStringLiteral("Conflicting local names: %1").arg(path);
                    ok = false;
                    break;
                }
                resultDirectories.insert(path);
            }
        }
    }
    struct stat currentRoot;
    ok = ok && ::lstat(QFile::encodeName(root).constData(), &currentRoot) == 0
        && S_ISDIR(currentRoot.st_mode) && openedRoot.st_dev == currentRoot.st_dev
        && openedRoot.st_ino == currentRoot.st_ino;
    ::close(rootFd);
    if (!ok) {
        if (error->isEmpty())
            *error = QStringLiteral("The shared sync folder changed while being read.");
        return false;
    }
    *files = resultFiles;
    *directories = resultDirectories;
    return true;
#else
    Q_UNUSED(paths);
    *watching = false;
    return scan(root, account, files, directories, error);
#endif
}

bool removeEmptyDirectory(const QString &root, const QString &relativePath, QString *error)
{
    if (!error)
        return false;
    error->clear();
    if (!QDir::isAbsolutePath(root) || !safeRelativePath(relativePath)) {
        *error = QStringLiteral("Invalid shared folder path.");
        return false;
    }
#ifdef Q_OS_UNIX
    int parent = ::open(QFile::encodeName(root).constData(),
                        O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (parent < 0) {
        *error = QStringLiteral("Cannot open the shared sync folder.");
        return false;
    }
    const QStringList segments = relativePath.split(QLatin1Char('/'));
    for (int i = 0; i + 1 < segments.size(); ++i) {
        const int next = ::openat(parent, QFile::encodeName(segments.at(i)).constData(),
                                  O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        ::close(parent);
        if (next < 0) {
            *error = QStringLiteral("Cannot open a parent folder safely.");
            return false;
        }
        parent = next;
    }
    const QByteArray name = QFile::encodeName(segments.last());
    const bool removed = ::unlinkat(parent, name.constData(), AT_REMOVEDIR) == 0;
    const bool durable = removed && ::fsync(parent) == 0;
    ::close(parent);
    if (!durable)
        *error = QStringLiteral("Cannot safely remove the folder; it may not be empty.");
    return durable;
#else
    *error = QStringLiteral("Safe shared folder removal is unavailable on this platform.");
    return false;
#endif
}

}

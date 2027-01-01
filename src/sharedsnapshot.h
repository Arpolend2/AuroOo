#ifndef SHAREDSNAPSHOT_H
#define SHAREDSNAPSHOT_H

#include "syncplanner.h"

#include <QMap>
#include <QSet>
#include <QString>

class QIODevice;

namespace SharedSnapshot {

bool scan(const QString &root, const QString &account,
          QMap<QString, SyncPlanner::Local> *files,
          QSet<QString> *directories, QString *error);

bool scanWatched(const QString &root, const QString &account, int watchFd,
                 QMap<int, QString> *watches, bool *watching,
                 QMap<QString, SyncPlanner::Local> *files,
                 QSet<QString> *directories, QString *error,
                 QMap<int, QSet<QString>> *fileWatches = nullptr);
bool scanChanged(const QString &root, const QString &account, int watchFd,
                 QMap<int, QString> *watches, bool *watching,
                 const QSet<QString> &paths, QMap<QString, SyncPlanner::Local> *files,
                 QSet<QString> *directories, QString *error,
                 QMap<int, QSet<QString>> *fileWatches = nullptr);

bool createPlaceholder(const QString &root, const QString &account,
                       const QString &relativePath, const QString &stagingDirectory,
                       QByteArray *hash, QString *error);
bool createDirectory(const QString &root, const QString &relativePath, QString *error);
bool removeEmptyDirectory(const QString &root, const QString &relativePath, QString *error);
bool moveToSibling(const QString &root, const QString &source,
                   const QString &target, bool directory, QString *error);
bool containsDirectory(const QString &root, const QString &relativePath, QString *error);
bool isFileAbsent(const QString &root, const QString &relativePath, QString *error);
bool copyVerifiedFile(const QString &root, const QString &relativePath,
                      const QByteArray &expectedHash, QIODevice *output, QString *error);
bool hashVerifiedFile(const QString &root, const QString &relativePath,
                      QByteArray *hash, QString *error);
bool quarantineFile(const QString &root, const QString &relativePath,
                    const QByteArray &expectedHash, const QString &backupDirectory,
                    const QString &backupName, QString *error);
bool quarantineDirectory(const QString &root, const QString &relativePath,
                         const QString &backupName, QString *error);
bool sharedRecoveryDirectory(const QString &root, bool create,
                             QString *directory, QString *error);
bool linkVerifiedFile(const QString &sourceRoot, const QString &sourceName,
                      const QString &targetRoot, const QString &targetPath,
                      const QByteArray &expectedHash, QString *error);
enum class ReplaceResult { Replaced, Changed, Error };
ReplaceResult replaceUnchangedFile(const QString &sourceRoot, const QString &sourceName,
                                   const QString &targetRoot, const QString &targetName,
                                   const QByteArray &oldHash, const QByteArray &newHash,
                                   QString *error);
bool resolvePlaceholder(const QString &root, const QString &account,
                        const QString &localPath, QString *remotePath,
                        QByteArray *hash, QString *error);

}

#endif

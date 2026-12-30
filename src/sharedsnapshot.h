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

bool createPlaceholder(const QString &root, const QString &account,
                       const QString &relativePath, const QString &stagingDirectory,
                       QByteArray *hash, QString *error);
bool createDirectory(const QString &root, const QString &relativePath, QString *error);
bool removeEmptyDirectory(const QString &root, const QString &relativePath, QString *error);
bool containsDirectory(const QString &root, const QString &relativePath, QString *error);
bool isFileAbsent(const QString &root, const QString &relativePath, QString *error);
bool copyVerifiedFile(const QString &root, const QString &relativePath,
                      const QByteArray &expectedHash, QIODevice *output, QString *error);
bool quarantineFile(const QString &root, const QString &relativePath,
                    const QByteArray &expectedHash, const QString &backupDirectory,
                    const QString &backupName, QString *error);
bool linkVerifiedFile(const QString &sourceRoot, const QString &sourceName,
                      const QString &targetRoot, const QString &targetPath,
                      const QByteArray &expectedHash, QString *error);
bool resolvePlaceholder(const QString &root, const QString &account,
                        const QString &localPath, QString *remotePath,
                        QByteArray *hash, QString *error);

}

#endif

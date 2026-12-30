#ifndef SYNCPLANNER_H
#define SYNCPLANNER_H

#include <QByteArray>
#include <QMap>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

namespace SyncPlanner {

enum LocalKind {
    Missing,
    Placeholder,
    File
};

struct Baseline {
    bool materialized = false;
    QByteArray etag;
    QByteArray hash;
};

struct Remote {
    explicit Remote(const QByteArray &tag = QByteArray())
        : etag(tag), size(0), sizeKnown(false) {}
    QByteArray etag;
    qulonglong size;
    bool sizeKnown;
};

struct Local {
    LocalKind kind = Missing;
    QByteArray hash;
};

enum Action {
    CreatePlaceholder,
    CreatePinnedPlaceholder,
    AdoptPlaceholder,
    UpdatePlaceholder,
    Download,
    Upload,
    DeleteLocal,
    DeleteRemote,
    RemoveMissingRecord,
    RestoreRemoteAfterConflict,
    RestoreLocalAfterConflict,
    PreserveBothAfterConflict,
    Conflict,
    CreateLocalDirectory,
    AdoptDirectory,
    CreateRemoteDirectory,
    DeleteLocalDirectory,
    DeleteRemoteDirectory,
    RemoveMissingDirectoryRecord
};

struct Change {
    QString path;
    Action action;
    QByteArray expectedEtag;
    QByteArray expectedHash;
};

bool hasStrongEtag(const QByteArray &etag);
QVector<Change> compare(const QMap<QString, Baseline> &baseline,
                        const QMap<QString, Remote> &remote,
                        const QMap<QString, Local> &local);
QVector<Change> compareDirectories(const QSet<QString> &baseline,
                                   const QMap<QString, Remote> &remote,
                                   const QSet<QString> &local,
                                   const QVector<Change> &fileChanges);
QStringList placeholderDownloads(const QString &selected,
                                 const QMap<QString, Baseline> &baseline,
                                 const QMap<QString, Remote> &remote,
                                 const QMap<QString, Local> &local);

}

#endif

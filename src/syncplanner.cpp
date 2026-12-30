#include "syncplanner.h"

#include <QSet>
#include <algorithm>

namespace SyncPlanner {

bool hasStrongEtag(const QByteArray &etag)
{
    if (etag.size() < 2 || etag.at(0) != '"' || etag.at(etag.size() - 1) != '"')
        return false;
    for (int i = 1; i < etag.size() - 1; ++i) {
        const unsigned char ch = static_cast<unsigned char>(etag.at(i));
        if (ch < 0x21 || ch == 0x22 || ch == 0x7f)
            return false;
    }
    return true;
}

QStringList placeholderDownloads(const QString &selected,
                                 const QMap<QString, Baseline> &baseline,
                                 const QMap<QString, Remote> &remote,
                                 const QMap<QString, Local> &local)
{
    const auto unchanged = [&baseline, &remote, &local](const QString &path) {
        if (!baseline.contains(path) || !remote.contains(path) || !local.contains(path))
            return false;
        const Baseline base = baseline.value(path);
        const Local device = local.value(path);
        return !base.materialized && hasStrongEtag(base.etag)
            && base.etag == remote.value(path).etag && !base.hash.isEmpty()
            && device.kind == Placeholder && device.hash == base.hash;
    };
    if (!unchanged(selected))
        return QStringList();

    QStringList result{selected};
    const int separator = selected.lastIndexOf(QLatin1Char('/'));
    const QString parent = separator < 0 ? QString() : selected.left(separator);
    for (auto it = remote.cbegin(); it != remote.cend(); ++it) {
        const QString path = it.key();
        const int index = path.lastIndexOf(QLatin1Char('/'));
        const QString candidateParent = index < 0 ? QString() : path.left(index);
        if (path == selected || candidateParent != parent || !it.value().sizeKnown
            || it.value().size > 5ULL * 1024 * 1024 || !unchanged(path))
            continue;
        result.append(path);
    }
    return result;
}

QVector<Change> compare(const QMap<QString, Baseline> &baseline,
                        const QMap<QString, Remote> &remote,
                        const QMap<QString, Local> &local)
{
    QSet<QString> keys;
    for (auto it = baseline.cbegin(); it != baseline.cend(); ++it)
        keys.insert(it.key());
    for (auto it = remote.cbegin(); it != remote.cend(); ++it)
        keys.insert(it.key());
    for (auto it = local.cbegin(); it != local.cend(); ++it)
        keys.insert(it.key());

    QStringList paths = keys.values();
    std::sort(paths.begin(), paths.end());
    QVector<Change> changes;
    for (const QString &path : paths) {
        const bool hadBase = baseline.contains(path);
        const bool hasRemote = remote.contains(path);
        const Baseline base = baseline.value(path);
        const Remote server = remote.value(path);
        const Local device = local.value(path);
        const bool hasLocal = device.kind != Missing;
        Action action = Conflict;
        bool changed = true;

        if (!hadBase) {
            if (hasRemote && !hasLocal && hasStrongEtag(server.etag))
                action = CreatePlaceholder;
            else if (hasRemote && device.kind == Placeholder && !device.hash.isEmpty()
                     && hasStrongEtag(server.etag))
                action = AdoptPlaceholder;
            else if (hasRemote && device.kind == File && !device.hash.isEmpty()
                     && hasStrongEtag(server.etag))
                action = PreserveBothAfterConflict;
            else if (!hasRemote && device.kind == File && !device.hash.isEmpty())
                action = Upload;
        } else if (!hasStrongEtag(base.etag)
                   || base.hash.isEmpty()
                   || (hasRemote && !hasStrongEtag(server.etag))
                   || (hasLocal && device.hash.isEmpty())) {
            action = Conflict;
        } else if (!hasRemote && !hasLocal) {
            action = RemoveMissingRecord;
        } else {
            const bool remoteChanged = !hasRemote || server.etag != base.etag;
            const bool localChanged = !hasLocal
                || (base.materialized
                    ? device.kind != File || device.hash != base.hash
                    : device.kind != Placeholder || device.hash != base.hash);
            if (!remoteChanged && !localChanged) {
                changed = false;
            } else if (remoteChanged && localChanged) {
                if (!hasRemote && device.kind == File)
                    action = RestoreLocalAfterConflict;
                else if (hasRemote && !hasLocal)
                    action = RestoreRemoteAfterConflict;
                else if (hasRemote && device.kind == File)
                    action = PreserveBothAfterConflict;
                else
                    action = Conflict;
            } else if (remoteChanged) {
                action = !hasRemote ? DeleteLocal
                    : base.materialized ? Download : UpdatePlaceholder;
            } else {
                action = !hasLocal ? DeleteRemote
                    : device.kind == File ? Upload : Conflict;
            }
        }

        if (changed)
            changes.append(Change{path, action, server.etag, device.hash});
    }
    return changes;
}

QVector<Change> compareDirectories(const QSet<QString> &baseline,
                                   const QMap<QString, Remote> &remote,
                                   const QSet<QString> &local,
                                   const QVector<Change> &fileChanges)
{
    QSet<QString> keys = baseline;
    keys.unite(local);
    for (auto it = remote.cbegin(); it != remote.cend(); ++it)
        keys.insert(it.key());
    QStringList paths = keys.values();
    std::sort(paths.begin(), paths.end());
    QVector<Change> changes;
    for (const QString &path : paths) {
        const bool hadBase = baseline.contains(path);
        const bool hasRemote = remote.contains(path);
        const bool hasLocal = local.contains(path);
        if (hasRemote && hasLocal && hadBase)
            continue;
        if (!hasRemote && !hasLocal && !hadBase)
            continue;

        Action action;
        if (hasRemote && hasLocal)
            action = AdoptDirectory;
        else if (!hasRemote && !hasLocal)
            action = RemoveMissingDirectoryRecord;
        else if (!hadBase)
            action = hasRemote ? CreateLocalDirectory : CreateRemoteDirectory;
        else
            action = hasRemote ? DeleteRemoteDirectory : DeleteLocalDirectory;

        if (hadBase) {
            const Action expectedFileAction = hasRemote ? DeleteRemote : DeleteLocal;
            const QString prefix = path + QLatin1Char('/');
            for (const Change &file : fileChanges) {
                if (file.path.startsWith(prefix) && file.action != expectedFileAction
                    && file.action != RemoveMissingRecord) {
                    action = Conflict;
                    break;
                }
            }
        }
        changes.append(Change{path, action, remote.value(path).etag, QByteArray()});
    }
    for (int i = changes.size() - 1; i >= 0; --i) {
        Change &parent = changes[i];
        if (parent.action != DeleteRemoteDirectory && parent.action != DeleteLocalDirectory
            && parent.action != RemoveMissingDirectoryRecord)
            continue;
        const QString prefix = parent.path + QLatin1Char('/');
        for (int j = i + 1; j < changes.size(); ++j) {
            if (changes[j].path.startsWith(prefix)
                && changes[j].action != parent.action
                && changes[j].action != RemoveMissingDirectoryRecord) {
                parent.action = Conflict;
                break;
            }
        }
    }
    return changes;
}

}

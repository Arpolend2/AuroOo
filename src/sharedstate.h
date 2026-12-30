#ifndef SHAREDSTATE_H
#define SHAREDSTATE_H

#include "syncplanner.h"

#include <QMap>
#include <QSet>
#include <QString>

namespace SharedState {

struct State {
    QMap<QString, SyncPlanner::Baseline> files;
    QSet<QString> directories;
    QMap<QString, QByteArray> directoryEtags;
};

struct PendingRemoval {
    QString path;
    QString backupName;
    SyncPlanner::Baseline baseline;
    bool hadBaseline = true;
    QByteArray sourceHash;
    QString stagedName;
    QByteArray newEtag;
    QByteArray newHash;
};

enum LoadResult {
    Loaded,
    NotFound,
    Invalid
};

LoadResult load(const QString &path, const QString &account, State *state, QString *error);
bool save(const QString &path, const QString &account, const State &state, QString *error);
LoadResult loadPendingRemoval(const QString &path, const QString &account,
                              PendingRemoval *pending, QString *error);
bool savePendingRemoval(const QString &path, const QString &account,
                        const PendingRemoval &pending, QString *error);

}

#endif

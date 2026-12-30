#include "sharedstate.h"

#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

bool safePath(const QString &path)
{
    if (path.isEmpty() || path.startsWith(QLatin1Char('/'))
        || path.endsWith(QLatin1Char('/')) || path.contains(QLatin1Char('\\')))
        return false;
    for (const QString &part : path.split(QLatin1Char('/'))) {
        if (part.isEmpty() || part == QStringLiteral(".") || part == QStringLiteral(".."))
            return false;
        for (const QChar ch : part) {
            if (ch.isNull() || ch.category() == QChar::Other_Control)
                return false;
        }
    }
    return true;
}

bool validHash(const QByteArray &hash)
{
    static const QRegularExpression expression(QStringLiteral("^[0-9a-f]{64}$"));
    return expression.match(QString::fromLatin1(hash)).hasMatch();
}

bool parentsExist(const QString &path, const QSet<QString> &directories)
{
    int slash = path.lastIndexOf(QLatin1Char('/'));
    while (slash >= 0) {
        const QString parent = path.left(slash);
        if (!directories.contains(parent))
            return false;
        slash = parent.lastIndexOf(QLatin1Char('/'));
    }
    return true;
}

bool validState(const SharedState::State &state)
{
    for (auto it = state.files.cbegin(); it != state.files.cend(); ++it) {
        if (!safePath(it.key()) || it.value().etag.isEmpty()
            || !validHash(it.value().hash) || state.directories.contains(it.key())
            || !parentsExist(it.key(), state.directories))
            return false;
    }
    for (const QString &path : state.directories) {
        if (!safePath(path) || !parentsExist(path, state.directories))
            return false;
    }
    for (auto it = state.directoryEtags.cbegin(); it != state.directoryEtags.cend(); ++it) {
        if ((!it.key().isEmpty() && !state.directories.contains(it.key()))
            || !SyncPlanner::hasStrongEtag(it.value()))
            return false;
    }
    return true;
}

bool writeDurable(const QString &path, const QByteArray &content, QString *error)
{
    QSaveFile file(path);
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly)
        || file.write(content) != content.size() || !file.flush()
#ifdef Q_OS_UNIX
        || ::fsync(file.handle()) != 0
#endif
        || !file.commit()) {
        *error = QStringLiteral("Cannot write sync state.");
        return false;
    }
#ifdef Q_OS_UNIX
    const int directory = ::open(QFile::encodeName(QFileInfo(path).absolutePath()).constData(),
                                 O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    const bool durable = directory >= 0 && ::fsync(directory) == 0;
    if (directory >= 0)
        ::close(directory);
    if (!durable) {
        *error = QStringLiteral("Cannot persist sync state safely.");
        return false;
    }
#endif
    return true;
}

}

namespace SharedState {

LoadResult load(const QString &path, const QString &account, State *state, QString *error)
{
    if (!state || !error)
        return Invalid;
    error->clear();
    if (account.isEmpty() || path.isEmpty()) {
        *error = QStringLiteral("Invalid sync state path or account.");
        return Invalid;
    }
    const QFileInfo info(path);
    if (info.isSymLink()) {
        *error = QStringLiteral("Sync state is a symbolic link.");
        return Invalid;
    }
    if (!info.exists())
        return NotFound;
    QFile file(path);
    if (!info.isFile() || !file.open(QIODevice::ReadOnly)) {
        *error = QStringLiteral("Cannot read sync state.");
        return Invalid;
    }
    const QByteArray data = file.readAll();
    if (file.error() != QFileDevice::NoError) {
        *error = QStringLiteral("Cannot read sync state.");
        return Invalid;
    }
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(data, &parseError);
    const QJsonObject root = document.object();
    if (parseError.error != QJsonParseError::NoError || !document.isObject()
        || root.value(QStringLiteral("version")).toInt(-1) != 1
        || root.value(QStringLiteral("account")).toString() != account
        || !root.value(QStringLiteral("files")).isObject()
        || !root.value(QStringLiteral("directories")).isArray()) {
        *error = QStringLiteral("Invalid sync state.");
        return Invalid;
    }
    State result;
    const QJsonObject files = root.value(QStringLiteral("files")).toObject();
    for (auto it = files.constBegin(); it != files.constEnd(); ++it) {
        if (!it.value().isObject()) {
            *error = QStringLiteral("Invalid sync file state.");
            return Invalid;
        }
        const QJsonObject item = it.value().toObject();
        if (!item.value(QStringLiteral("materialized")).isBool()
            || !item.value(QStringLiteral("etag")).isString()
            || !item.value(QStringLiteral("hash")).isString()) {
            *error = QStringLiteral("Invalid sync file state.");
            return Invalid;
        }
        SyncPlanner::Baseline baseline;
        baseline.materialized = item.value(QStringLiteral("materialized")).toBool();
        baseline.etag = item.value(QStringLiteral("etag")).toString().toUtf8();
        baseline.hash = item.value(QStringLiteral("hash")).toString().toLatin1();
        result.files.insert(it.key(), baseline);
    }
    const QJsonArray directories = root.value(QStringLiteral("directories")).toArray();
    for (const QJsonValue &directory : directories) {
        if (!directory.isString() || result.directories.contains(directory.toString())) {
            *error = QStringLiteral("Invalid sync directory state.");
            return Invalid;
        }
        result.directories.insert(directory.toString());
    }
    if (root.contains(QStringLiteral("directoryEtags"))) {
        if (!root.value(QStringLiteral("directoryEtags")).isObject()) {
            *error = QStringLiteral("Invalid directory versions.");
            return Invalid;
        }
        const QJsonObject tags = root.value(QStringLiteral("directoryEtags")).toObject();
        for (auto it = tags.constBegin(); it != tags.constEnd(); ++it) {
            if (!it.value().isString()) {
                *error = QStringLiteral("Invalid directory version.");
                return Invalid;
            }
            result.directoryEtags.insert(it.key(), it.value().toString().toUtf8());
        }
    }
    if (!validState(result)) {
        *error = QStringLiteral("Unsafe sync state.");
        return Invalid;
    }
    *state = result;
    return Loaded;
}

bool save(const QString &path, const QString &account, const State &state, QString *error)
{
    if (!error)
        return false;
    error->clear();
    if (path.isEmpty() || account.isEmpty() || !validState(state)
        || QFileInfo(path).isSymLink()) {
        *error = QStringLiteral("Cannot save invalid sync state.");
        return false;
    }
    QJsonObject files;
    for (auto it = state.files.cbegin(); it != state.files.cend(); ++it) {
        QJsonObject entry;
        entry.insert(QStringLiteral("materialized"), it.value().materialized);
        entry.insert(QStringLiteral("etag"), QString::fromUtf8(it.value().etag));
        entry.insert(QStringLiteral("hash"), QString::fromLatin1(it.value().hash));
        files.insert(it.key(), entry);
    }
    QStringList sorted = state.directories.values();
    sorted.sort();
    QJsonArray directories;
    for (const QString &directory : sorted)
        directories.append(directory);
    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    root.insert(QStringLiteral("account"), account);
    root.insert(QStringLiteral("files"), files);
    root.insert(QStringLiteral("directories"), directories);
    QJsonObject tags;
    for (auto it = state.directoryEtags.cbegin(); it != state.directoryEtags.cend(); ++it)
        tags.insert(it.key(), QString::fromUtf8(it.value()));
    root.insert(QStringLiteral("directoryEtags"), tags);
    const QByteArray content = QJsonDocument(root).toJson(QJsonDocument::Compact);
    return writeDurable(path, content, error);
}

bool savePendingRemoval(const QString &path, const QString &account,
                        const PendingRemoval &pending, QString *error)
{
    if (!error)
        return false;
    error->clear();
    if (path.isEmpty() || account.isEmpty() || QFileInfo(path).isSymLink()
        || !safePath(pending.path) || !safePath(pending.backupName)
        || pending.backupName.contains(QLatin1Char('/'))
        || !validHash(pending.baseline.hash)
        || (!pending.sourceHash.isEmpty()
            && (!validHash(pending.sourceHash) || pending.stagedName.isEmpty()))
        || (!pending.hadBaseline && (pending.stagedName.isEmpty()
                                     || !pending.baseline.materialized))
        || !SyncPlanner::hasStrongEtag(pending.baseline.etag)
        || (!pending.stagedName.isEmpty()
            && (!safePath(pending.stagedName) || pending.stagedName.contains(QLatin1Char('/'))
                || pending.stagedName == pending.backupName || !validHash(pending.newHash)
                || !SyncPlanner::hasStrongEtag(pending.newEtag)))
        || (pending.stagedName.isEmpty()
            && (!pending.newHash.isEmpty() || !pending.newEtag.isEmpty()))) {
        *error = QStringLiteral("Cannot save invalid recovery information.");
        return false;
    }
    QJsonObject data;
    data.insert(QStringLiteral("version"), 1);
    data.insert(QStringLiteral("account"), account);
    data.insert(QStringLiteral("path"), pending.path);
    data.insert(QStringLiteral("backup"), pending.backupName);
    data.insert(QStringLiteral("materialized"), pending.baseline.materialized);
    data.insert(QStringLiteral("etag"), QString::fromUtf8(pending.baseline.etag));
    data.insert(QStringLiteral("hash"), QString::fromLatin1(pending.baseline.hash));
    if (!pending.hadBaseline)
        data.insert(QStringLiteral("hadBaseline"), false);
    if (!pending.sourceHash.isEmpty())
        data.insert(QStringLiteral("sourceHash"), QString::fromLatin1(pending.sourceHash));
    if (!pending.stagedName.isEmpty()) {
        data.insert(QStringLiteral("staged"), pending.stagedName);
        data.insert(QStringLiteral("newEtag"), QString::fromUtf8(pending.newEtag));
        data.insert(QStringLiteral("newHash"), QString::fromLatin1(pending.newHash));
    }
    return writeDurable(path, QJsonDocument(data).toJson(QJsonDocument::Compact), error);
}

LoadResult loadPendingRemoval(const QString &path, const QString &account,
                              PendingRemoval *pending, QString *error)
{
    if (!pending || !error)
        return Invalid;
    error->clear();
    const QFileInfo info(path);
    if (path.isEmpty() || account.isEmpty() || info.isSymLink()) {
        *error = QStringLiteral("Invalid recovery information.");
        return Invalid;
    }
    if (!info.exists())
        return NotFound;
    QFile file(path);
    if (!info.isFile() || info.size() > 16384 || !file.open(QIODevice::ReadOnly)) {
        *error = QStringLiteral("Cannot read recovery information.");
        return Invalid;
    }
    const QByteArray content = file.read(16385);
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(content, &parseError);
    const QJsonObject data = document.object();
    PendingRemoval result;
    result.path = data.value(QStringLiteral("path")).toString();
    result.backupName = data.value(QStringLiteral("backup")).toString();
    result.baseline.materialized = data.value(QStringLiteral("materialized")).toBool();
    result.baseline.etag = data.value(QStringLiteral("etag")).toString().toUtf8();
    result.baseline.hash = data.value(QStringLiteral("hash")).toString().toLatin1();
    result.hadBaseline = data.value(QStringLiteral("hadBaseline")).toBool(true);
    result.sourceHash = data.value(QStringLiteral("sourceHash")).toString().toLatin1();
    result.stagedName = data.value(QStringLiteral("staged")).toString();
    result.newEtag = data.value(QStringLiteral("newEtag")).toString().toUtf8();
    result.newHash = data.value(QStringLiteral("newHash")).toString().toLatin1();
    if (file.error() != QFileDevice::NoError || content.size() > 16384
        || parseError.error != QJsonParseError::NoError
        || !document.isObject() || data.value(QStringLiteral("version")).toInt(-1) != 1
        || data.value(QStringLiteral("account")).toString() != account
        || !data.value(QStringLiteral("materialized")).isBool()
        || !safePath(result.path) || !safePath(result.backupName)
        || result.backupName.contains(QLatin1Char('/'))
        || !validHash(result.baseline.hash) || !SyncPlanner::hasStrongEtag(result.baseline.etag)
        || (data.contains(QStringLiteral("sourceHash"))
            && (!validHash(result.sourceHash) || result.stagedName.isEmpty()))
        || (data.contains(QStringLiteral("hadBaseline"))
            && !data.value(QStringLiteral("hadBaseline")).isBool())
        || (!result.hadBaseline && (result.stagedName.isEmpty()
                                    || !result.baseline.materialized))
        || (!result.stagedName.isEmpty()
            && (!safePath(result.stagedName) || result.stagedName.contains(QLatin1Char('/'))
                || result.stagedName == result.backupName || !validHash(result.newHash)
                || !SyncPlanner::hasStrongEtag(result.newEtag)))
        || (result.stagedName.isEmpty()
            && (data.contains(QStringLiteral("staged")) || data.contains(QStringLiteral("newEtag"))
                || data.contains(QStringLiteral("newHash"))))) {
        *error = QStringLiteral("Invalid recovery information.");
        return Invalid;
    }
    *pending = result;
    return Loaded;
}

}

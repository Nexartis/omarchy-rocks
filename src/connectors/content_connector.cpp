#include "connectors/content_connector.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonDocument>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QXmlStreamReader>
#include <algorithm>
#include <limits>
#include <memory>

#include "platform/app_identity.h"
#include "platform/fs_util.h"

namespace {

constexpr const char *kUa = "OmarchyRocks/2.4.0 (+https://omarchyrocks.com)";

bool isAllowedLocalMediaSuffix(const QString &suffix) {
    const QString s = suffix.toLower();
    return s == QStringLiteral("mp4") || s == QStringLiteral("mkv") || s == QStringLiteral("webm")
           || s == QStringLiteral("mov") || s == QStringLiteral("m4v") || s == QStringLiteral("m3u8")
           || s == QStringLiteral("mp3") || s == QStringLiteral("flac") || s == QStringLiteral("ogg")
           || s == QStringLiteral("wav");
}

bool isVideoFileSuffix(const QString &suffix) {
    const QString s = suffix.toLower();
    return s == QStringLiteral("mp4") || s == QStringLiteral("mkv") || s == QStringLiteral("webm")
           || s == QStringLiteral("mov") || s == QStringLiteral("m4v");
}

bool isImageFileSuffix(const QString &suffix) {
    const QString s = suffix.toLower();
    return s == QStringLiteral("png") || s == QStringLiteral("jpg") || s == QStringLiteral("jpeg")
           || s == QStringLiteral("webp");
}

bool isExcludedLocalDirName(const QString &dirName) {
    if (dirName.isEmpty() || dirName.startsWith(QLatin1Char('.')))
        return true;
    const QString low = dirName.toLower();
    return low == QStringLiteral("assets") || low == QStringLiteral("segments") || low == QStringLiteral("tmp")
           || low == QStringLiteral("temp") || low == QStringLiteral("scratch") || low == QStringLiteral("cache")
           || low == QStringLiteral("models") || low == QStringLiteral("__pycache__")
           || low == QStringLiteral("node_modules") || low == QStringLiteral("takes")
           || low == QStringLiteral("clips") || low == QStringLiteral("raw") || low == QStringLiteral("proxy")
           || low == QStringLiteral("proxies") || low == QStringLiteral("captures");
}

bool isExcludedIntermediateFileName(const QString &lowerBase) {
    static const QStringList kExcludedPrefixes = {
        QStringLiteral("wan22-"),  QStringLiteral("wan22_"),  QStringLiteral("wan21-"),  QStringLiteral("wan21_"),
        QStringLiteral("wan-"),    QStringLiteral("wan_"),    QStringLiteral("rife-"),   QStringLiteral("rife_"),
        QStringLiteral("cap-"),    QStringLiteral("cap_"),    QStringLiteral("kf-"),     QStringLiteral("kf_"),
        QStringLiteral("raw-"),    QStringLiteral("raw_"),    QStringLiteral("tmp-"),    QStringLiteral("tmp_"),
        QStringLiteral("scratch-"), QStringLiteral("scratch_"), QStringLiteral("proof-"), QStringLiteral("proof_"),
    };
    for (const QString &p : kExcludedPrefixes) {
        if (lowerBase.startsWith(p))
            return true;
    }
    if (lowerBase.contains(QStringLiteral("wan22")) || lowerBase.contains(QStringLiteral("rife60"))
        || lowerBase.contains(QStringLiteral("-rife-")) || lowerBase.contains(QStringLiteral("_rife_")))
        return true;

    static const QStringList kExcludedSuffixes = {
        QStringLiteral("_x_cut"),  QStringLiteral("-x-cut"),  QStringLiteral("_xcut"),   QStringLiteral("-xcut"),
        QStringLiteral("_x"),      QStringLiteral("-x"),      QStringLiteral("_web"),    QStringLiteral("-web"),
        QStringLiteral("_ambient"), QStringLiteral("-ambient"), QStringLiteral("_preview"), QStringLiteral("-preview"),
        QStringLiteral("_proxy"),  QStringLiteral("-proxy"),  QStringLiteral("_draft"),  QStringLiteral("-draft"),
        QStringLiteral("_24fps"),  QStringLiteral("-24fps"),  QStringLiteral("_rife"),   QStringLiteral("-rife"),
        QStringLiteral("_raw"),    QStringLiteral("-raw"),    QStringLiteral("_tmp"),    QStringLiteral("-tmp"),
        QStringLiteral("_temp"),   QStringLiteral("-temp"),   QStringLiteral("_cut"),    QStringLiteral("-cut"),
    };
    for (const QString &s : kExcludedSuffixes) {
        if (lowerBase.endsWith(s))
            return true;
    }
    return false;
}

bool isExplicitMasterFileName(const QString &lowerBase) {
    if (lowerBase == QStringLiteral("master"))
        return true;
    if (lowerBase.endsWith(QStringLiteral("_master")) || lowerBase.endsWith(QStringLiteral("-master"))
        || lowerBase.contains(QStringLiteral("_master_")) || lowerBase.contains(QStringLiteral("-master-"))
        || lowerBase.contains(QStringLiteral("_master-")) || lowerBase.contains(QStringLiteral("-master_")))
        return true;
    if (lowerBase.contains(QStringLiteral("_archival")) || lowerBase.contains(QStringLiteral("-archival"))
        || lowerBase.startsWith(QStringLiteral("archival")))
        return true;
    if (lowerBase.contains(QStringLiteral("_1080p60")) || lowerBase.contains(QStringLiteral("-1080p60"))
        || lowerBase.contains(QStringLiteral("_4k60")) || lowerBase.contains(QStringLiteral("-4k60"))
        || lowerBase.contains(QStringLiteral("_2160p")) || lowerBase.contains(QStringLiteral("-2160p")))
        return true;
    if (lowerBase.endsWith(QStringLiteral("_final")) || lowerBase.endsWith(QStringLiteral("-final"))
        || lowerBase.contains(QStringLiteral("-release")) || lowerBase.contains(QStringLiteral("_release")))
        return true;
    return false;
}

QString humanizeLocalTitle(const QString &rawName) {
    QString s = rawName.trimmed();
    static const QRegularExpression trailingTagRe(
        QStringLiteral("(?:[-_](?:master|archival(?:[-_][a-z0-9]+)?|1080p60|4k60|2160p|final))$"),
        QRegularExpression::CaseInsensitiveOption);
    s.remove(trailingTagRe);
    s.replace(QLatin1Char('_'), QLatin1Char(' '));
    s.replace(QLatin1Char('-'), QLatin1Char(' '));
    static const QRegularExpression multiSpace(QStringLiteral("\\s+"));
    s = s.simplified();
    if (s.isEmpty())
        return rawName;

    static const QSet<QString> kAcronyms = {
        QStringLiteral("ocme"), QStringLiteral("aimvc"), QStringLiteral("dj"), QStringLiteral("m5"),
        QStringLiteral("4k"),   QStringLiteral("hd"),    QStringLiteral("ai"), QStringLiteral("vr"),
        QStringLiteral("ep"),   QStringLiteral("vid"),   QStringLiteral("v2"), QStringLiteral("v3"),
        QStringLiteral("v4"),   QStringLiteral("v5"),    QStringLiteral("dsp"),
    };
    QStringList words = s.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    for (QString &w : words) {
        const QString low = w.toLower();
        if (kAcronyms.contains(low)) {
            w = low.toUpper();
        } else if (!w.isEmpty() && w.at(0).isLetter()) {
            w[0] = w.at(0).toUpper();
        }
    }
    return words.join(QLatin1Char(' '));
}

QJsonObject readJsonObjectFile(const QString &path) {
    QFile f(path);
    if (!f.exists() || f.size() <= 0 || f.size() > 2 * 1024 * 1024)
        return {};
    if (!f.open(QIODevice::ReadOnly))
        return {};
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return {};
    return doc.object();
}

QString findSiblingThumbnail(const QString &dirPath, const QString &canonRoot) {
    const QDir dir(dirPath);
    if (!dir.exists())
        return {};
    const QFileInfoList files = dir.entryInfoList(QDir::Files | QDir::Readable, QDir::Name);
    QString bestPath;
    int bestPriority = 0;
    for (const QFileInfo &fi : files) {
        if (!isImageFileSuffix(fi.suffix()))
            continue;
        const QString canon = fi.canonicalFilePath();
        if (canon.isEmpty())
            continue;
        if (!canonRoot.isEmpty() && !canon.startsWith(canonRoot + QLatin1Char('/')))
            continue;
        const QString low = fi.completeBaseName().toLower();
        int prio = 0;
        if (low.contains(QStringLiteral("poster")))
            prio = 3;
        else if (low.contains(QStringLiteral("thumb")))
            prio = 2;
        else if (low.contains(QStringLiteral("contact_sheet")) || low.contains(QStringLiteral("contact-sheet")))
            prio = 1;
        if (prio > bestPriority) {
            bestPriority = prio;
            bestPath = canon;
        }
    }
    return bestPath.isEmpty() ? QString() : QUrl::fromLocalFile(bestPath).toString();
}

QString firstNonEmptyString(const std::initializer_list<QString> &candidates) {
    for (const QString &c : candidates) {
        const QString t = c.trimmed();
        if (!t.isEmpty())
            return t;
    }
    return {};
}

bool isPathWithinCanonicalRoot(const QString &canonFile, const QString &canonRoot) {
    if (canonFile.isEmpty() || canonRoot.isEmpty())
        return false;
    return canonFile.startsWith(canonRoot + QLatin1Char('/'));
}

void collectManifestMasterPaths(const QString &dirPath, const QString &canonRoot, QSet<QString> *outMasters) {
    static const QStringList kSidecars = {
        QStringLiteral("manifest.json"),
        QStringLiteral("receipt.json"),
        QStringLiteral("render-receipt.json"),
    };
    for (const QString &name : kSidecars) {
        const QJsonObject obj = readJsonObjectFile(dirPath + QLatin1Char('/') + name);
        if (obj.isEmpty())
            continue;
        const QStringList pathKeys = {
            QStringLiteral("outputMasterPath"),
            QStringLiteral("studioMasterPath"),
            QStringLiteral("masterPath"),
        };
        for (const QString &k : pathKeys) {
            const QString p = obj.value(k).toString().trimmed();
            if (p.isEmpty())
                continue;
            const QFileInfo fi(p);
            if (!fi.exists() || !fi.isFile())
                continue;
            const QString canon = fi.canonicalFilePath();
            if (isPathWithinCanonicalRoot(canon, canonRoot))
                outMasters->insert(canon);
        }
    }
}

bool isPrivateOrLoopbackHost(const QString &host) {
    QString h = host.trimmed().toLower();
    while (h.endsWith(QLatin1Char('.')))
        h.chop(1);
    if (h.startsWith(QLatin1Char('[')) && h.endsWith(QLatin1Char(']')) && h.size() >= 2)
        h = h.mid(1, h.size() - 2);
    if (const qsizetype pct = h.indexOf(QLatin1Char('%')); pct >= 0)
        h = h.left(pct);
    if (h.isEmpty() || h == QStringLiteral("localhost") || h.endsWith(QStringLiteral(".localhost"))
        || h.endsWith(QStringLiteral(".local")) || h.endsWith(QStringLiteral(".internal"))
        || h.endsWith(QStringLiteral(".localdomain")) || h.endsWith(QStringLiteral(".arpa"))
        || h == QStringLiteral("metadata.goog") || h.endsWith(QStringLiteral(".metadata.goog"))
        || h == QStringLiteral("instance-data") || h.endsWith(QStringLiteral(".instance-data")))
        return true;
    QHostAddress addr;
    if (addr.setAddress(h)) {
        if (addr.isLoopback() || addr.isLinkLocal() || addr.isMulticast() || addr.isNull()
            || addr.isUniqueLocalUnicast() || !addr.isGlobal())
            return true;
        bool okV4 = false;
        const quint32 ip = addr.toIPv4Address(&okV4);
        if (okV4) {
            if ((ip & 0xFF000000u) == 0x7F000000u       // 127.0.0.0/8
                || (ip & 0xFF000000u) == 0x0A000000u    // 10.0.0.0/8
                || (ip & 0xFFF00000u) == 0xAC100000u    // 172.16.0.0/12
                || (ip & 0xFFFF0000u) == 0xC0A80000u    // 192.168.0.0/16
                || (ip & 0xFFFF0000u) == 0xA9FE0000u    // 169.254.0.0/16
                || (ip & 0xFFC00000u) == 0x64400000u    // 100.64.0.0/10 (CGNAT)
                || (ip & 0xFF000000u) == 0x00000000u)   // 0.0.0.0/8
                return true;
        }
        return false;
    }
    static const QRegularExpression allNumLabels(
        QStringLiteral(R"(^(?:0x[0-9a-f]+|0[0-7]*|[0-9]+)(?:\.(?:0x[0-9a-f]+|0[0-7]*|[0-9]+)){0,3}$)"),
        QRegularExpression::CaseInsensitiveOption);
    if (allNumLabels.match(h).hasMatch())
        return true;
    return false;
}

int parseRuntimeSeconds(const QString &runtimeStr) {
    const QString s = runtimeStr.trimmed();
    if (s.isEmpty())
        return 0;
    bool ok = false;
    const int plain = s.toInt(&ok);
    if (ok)
        return plain * 60;
    const QStringList parts = s.split(QLatin1Char(':'));
    if (parts.size() == 2)
        return parts[0].toInt() * 60 + parts[1].toInt();
    if (parts.size() == 3)
        return parts[0].toInt() * 3600 + parts[1].toInt() * 60 + parts[2].toInt();
    return 0;
}

QString formatDurationLabel(int sec) {
    if (sec <= 0)
        return QString();
    const int h = sec / 3600;
    const int m = (sec % 3600) / 60;
    const int s = sec % 60;
    if (h > 0)
        return QStringLiteral("%1:%2:%3").arg(h).arg(m, 2, 10, QLatin1Char('0')).arg(s, 2, 10, QLatin1Char('0'));
    return QStringLiteral("%1:%2").arg(m).arg(s, 2, 10, QLatin1Char('0'));
}

QString iptvCacheDir() {
    return omarchy::fs::xdgCacheDir(AppIdentity{}.appId);
}

} // namespace

QJsonObject MediaItem::toJson() const {
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("connector"), connector},
        {QStringLiteral("title"), title},
        {QStringLiteral("creator"), creator},
        {QStringLiteral("durationSec"), durationSec},
        {QStringLiteral("thumbnailUrl"), thumbnailUrl},
        {QStringLiteral("sourceUri"), sourceUri},
        {QStringLiteral("playableUrl"), playableUrl},
        {QStringLiteral("channelRef"), channelRef},
        {QStringLiteral("live"), live},
    };
}

MediaItem MediaItem::fromJson(const QJsonObject &obj) {
    MediaItem m;
    m.id = obj.value(QStringLiteral("id")).toString();
    m.connector = obj.value(QStringLiteral("connector")).toString(QStringLiteral("iptv"));
    m.title = obj.value(QStringLiteral("title")).toString();
    m.creator = obj.value(QStringLiteral("creator")).toString();
    m.durationSec = obj.value(QStringLiteral("durationSec")).toInt(0);
    m.thumbnailUrl = obj.value(QStringLiteral("thumbnailUrl")).toString();
    m.sourceUri = obj.value(QStringLiteral("sourceUri")).toString();
    m.playableUrl = obj.value(QStringLiteral("playableUrl")).toString();
    m.channelRef = obj.value(QStringLiteral("channelRef")).toString();
    m.live = obj.value(QStringLiteral("live")).toBool(false);
    return m;
}

QVariantMap MediaItem::toVariantMap() const {
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("connector"), connector},
        {QStringLiteral("title"), title},
        {QStringLiteral("creator"), creator},
        {QStringLiteral("durationSec"), durationSec},
        {QStringLiteral("durationLabel"), formatDurationLabel(durationSec)},
        {QStringLiteral("thumbnailUrl"), thumbnailUrl},
        {QStringLiteral("sourceUri"), sourceUri},
        {QStringLiteral("playableUrl"), playableUrl},
        {QStringLiteral("channelRef"), channelRef},
        {QStringLiteral("live"), live},
    };
}

QString MediaItem::canonicalKey() const {
    if (!sourceUri.trimmed().isEmpty()) {
        QUrl u(sourceUri.trimmed());
        if (u.isValid() && !u.host().isEmpty()) {
            QUrlQuery q(u);
            q.removeQueryItem(QStringLiteral("utm_source"));
            q.removeQueryItem(QStringLiteral("utm_medium"));
            q.removeQueryItem(QStringLiteral("si"));
            q.removeQueryItem(QStringLiteral("t"));
            u.setQuery(q);
            return u.toString(QUrl::RemoveFragment).toLower();
        }
        return sourceUri.trimmed().toLower();
    }
    return id.trimmed().toLower();
}

QJsonObject SmartChannel::toJson() const {
    QJsonArray itemArr;
    for (const MediaItem &item : items)
        itemArr.append(item.toJson());
    QJsonArray connArr;
    for (const QString &c : connectors)
        connArr.append(c);
    QJsonArray tagArr;
    for (const QString &t : tags)
        tagArr.append(t);
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("title"), title},
        {QStringLiteral("subtitle"), subtitle},
        {QStringLiteral("description"), description},
        {QStringLiteral("genre"), genre},
        {QStringLiteral("mood"), mood},
        {QStringLiteral("curatorNote"), curatorNote},
        {QStringLiteral("folder"), folder},
        {QStringLiteral("tags"), tagArr},
        {QStringLiteral("playMode"), playMode},
        {QStringLiteral("query"), query},
        {QStringLiteral("connectors"), connArr},
        {QStringLiteral("items"), itemArr},
        {QStringLiteral("cursor"), cursor},
        {QStringLiteral("featured"), featured},
        {QStringLiteral("featuredRank"), featuredRank},
        {QStringLiteral("communityId"), communityId},
        {QStringLiteral("communitySlug"), communitySlug},
        {QStringLiteral("updatedAt"), updatedAt},
    };
}

SmartChannel SmartChannel::fromJson(const QJsonObject &obj) {
    SmartChannel sc;
    sc.id = obj.value(QStringLiteral("id")).toString();
    sc.title = obj.value(QStringLiteral("title")).toString();
    sc.subtitle = obj.value(QStringLiteral("subtitle")).toString();
    sc.description = obj.value(QStringLiteral("description")).toString();
    sc.genre = obj.value(QStringLiteral("genre")).toString();
    sc.mood = obj.value(QStringLiteral("mood")).toString();
    sc.curatorNote = obj.value(QStringLiteral("curatorNote")).toString();
    sc.folder = obj.value(QStringLiteral("folder")).toString();
    sc.playMode = obj.value(QStringLiteral("playMode")).toString(QStringLiteral("sequential"));
    sc.query = obj.value(QStringLiteral("query")).toString();
    sc.cursor = obj.value(QStringLiteral("cursor")).toInt(0);
    sc.featured = obj.value(QStringLiteral("featured")).toBool(false);
    sc.featuredRank = obj.value(QStringLiteral("featuredRank")).toInt(0);
    sc.communityId = obj.value(QStringLiteral("communityId")).toString();
    sc.communitySlug = obj.value(QStringLiteral("communitySlug")).toString();
    sc.updatedAt = obj.value(QStringLiteral("updatedAt")).toString();
    for (const QJsonValue &v : obj.value(QStringLiteral("tags")).toArray())
        sc.tags.append(v.toString());
    for (const QJsonValue &v : obj.value(QStringLiteral("connectors")).toArray())
        sc.connectors.append(v.toString());
    for (const QJsonValue &v : obj.value(QStringLiteral("items")).toArray())
        sc.items.append(MediaItem::fromJson(v.toObject()));
    return sc;
}

int SmartChannel::totalDurationSec() const {
    qint64 total = 0;
    for (const MediaItem &item : items)
        total += qMax(0, item.durationSec);
    return static_cast<int>(qMin<qint64>(total, std::numeric_limits<int>::max()));
}

QVariantMap SmartChannel::toVariantMap() const {
    QVariantList list;
    for (const MediaItem &item : items)
        list.append(item.toVariantMap());
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("title"), title},
        {QStringLiteral("subtitle"), subtitle},
        {QStringLiteral("description"), description},
        {QStringLiteral("genre"), genre},
        {QStringLiteral("mood"), mood},
        {QStringLiteral("curatorNote"), curatorNote},
        {QStringLiteral("folder"), folder},
        {QStringLiteral("tags"), tags},
        {QStringLiteral("playMode"), playMode},
        {QStringLiteral("query"), query},
        {QStringLiteral("connectors"), connectors},
        {QStringLiteral("items"), list},
        {QStringLiteral("itemCount"), static_cast<int>(items.size())},
        {QStringLiteral("totalDurationSec"), totalDurationSec()},
        {QStringLiteral("totalDurationLabel"), formatDurationLabel(totalDurationSec())},
        {QStringLiteral("cursor"), cursor},
        {QStringLiteral("featured"), featured},
        {QStringLiteral("featuredRank"), featuredRank},
        {QStringLiteral("communityId"), communityId},
        {QStringLiteral("communitySlug"), communitySlug},
        {QStringLiteral("updatedAt"), updatedAt},
    };
}

ConnectorManager::ConnectorManager(QObject *parent)
    : QObject(parent),
      m_localMediaDir(QStandardPaths::writableLocation(QStandardPaths::MoviesLocation)) {
    if (m_localMediaDir.isEmpty())
        m_localMediaDir = QDir::homePath() + QStringLiteral("/Videos");
    m_cacheSaveTimer.setSingleShot(true);
    m_cacheSaveTimer.setInterval(1500);
    connect(&m_cacheSaveTimer, &QTimer::timeout, this, [this] { saveUrlCacheNow(); });
}

void ConnectorManager::setCacheDir(const QString &dirPath) {
    const QString cleaned = dirPath.trimmed();
    if (cleaned == m_cacheDir)
        return;
    if (m_cacheSaveTimer.isActive()) {
        m_cacheSaveTimer.stop();
        saveUrlCacheNow();
    }
    m_urlCache.clear();
    m_cacheDir = cleaned;
    loadUrlCache();
}

bool ConnectorManager::hasWarmUrl(const QString &sourceUri) const {
    if (sourceUri.isEmpty())
        return false;
    const auto it = m_urlCache.constFind(sourceUri);
    if (it == m_urlCache.constEnd() || it->negative)
        return false;
    // Consider warm if valid for at least another 2 minutes.
    return it->expiresAtMs > (QDateTime::currentMSecsSinceEpoch() + 120000);
}

QString ConnectorManager::findYtDlpExecutable() const {
    if (!m_ytDlpProbed || (!m_cachedYtDlpPath.isEmpty() && !QFileInfo::exists(m_cachedYtDlpPath))) {
        m_cachedYtDlpPath = QStandardPaths::findExecutable(QStringLiteral("yt-dlp"));
        m_ytDlpProbed = true;
    }
    return m_cachedYtDlpPath;
}

QVariantMap ConnectorManager::statusMap() const {
    return {
        {QStringLiteral("youtubeEnabled"), m_youtubeEnabled},
        {QStringLiteral("youtubeAvailable"), !findYtDlpExecutable().isEmpty()},
        {QStringLiteral("peertubeEnabled"), m_peertubeEnabled},
        {QStringLiteral("archiveEnabled"), m_archiveEnabled},
        {QStringLiteral("nasaEnabled"), m_nasaEnabled},
        {QStringLiteral("cccEnabled"), m_cccEnabled},
        {QStringLiteral("iptvOrgEnabled"), m_iptvOrgEnabled},
        {QStringLiteral("localMediaEnabled"), m_localMediaEnabled},
        {QStringLiteral("localMediaDir"), m_localMediaDir},
        {QStringLiteral("maxResolution"), m_maxResolution},
        {QStringLiteral("warmUrlCacheEntries"), static_cast<int>(m_urlCache.size())},
    };
}

QList<MediaItem> ConnectorManager::deduplicateAndInterleave(const QList<QList<MediaItem>> &buckets,
                                                            const QSet<QString> &excludeKeys) {
    QList<MediaItem> out;
    QSet<QString> seen = excludeKeys;
    int maxLen = 0;
    for (const auto &b : buckets)
        maxLen = qMax(maxLen, static_cast<int>(b.size()));

    for (int i = 0; i < maxLen; ++i) {
        for (const auto &b : buckets) {
            if (i >= b.size())
                continue;
            const MediaItem &m = b.at(i);
            const QString key = m.canonicalKey();
            if (key.isEmpty() || seen.contains(key))
                continue;
            seen.insert(key);
            out.append(m);
        }
    }
    return out;
}

QList<MediaItem> ConnectorManager::parseYtDlpFlatJsonLines(const QByteArray &ndjson) {
    QList<MediaItem> out;
    for (const QByteArray &raw : ndjson.split('\n')) {
        const QByteArray trimmed = raw.trimmed();
        if (trimmed.isEmpty() || !trimmed.startsWith('{'))
            continue;
        QJsonParseError err;
        const QJsonDocument doc = QJsonDocument::fromJson(trimmed, &err);
        if (err.error != QJsonParseError::NoError || !doc.isObject())
            continue;
        const QJsonObject obj = doc.object();
        const QString id = obj.value(QStringLiteral("id")).toString().trimmed();
        const QString title = obj.value(QStringLiteral("title")).toString().trimmed();
        if (id.isEmpty() || title.isEmpty())
            continue;

        MediaItem item;
        item.id = QStringLiteral("yt-") + id;
        item.connector = QStringLiteral("youtube");
        item.title = title;
        item.creator = obj.value(QStringLiteral("channel")).toString(
            obj.value(QStringLiteral("uploader")).toString(QStringLiteral("YouTube")));
        item.channelRef = obj.value(QStringLiteral("channel_id")).toString().trimmed();
        item.durationSec = qRound(obj.value(QStringLiteral("duration")).toDouble(0.0));
        item.live = obj.value(QStringLiteral("live_status")).toString() == QStringLiteral("is_live");
        QString url = obj.value(QStringLiteral("webpage_url")).toString().trimmed();
        if (url.isEmpty())
            url = obj.value(QStringLiteral("url")).toString().trimmed();
        if (!url.startsWith(QStringLiteral("http")))
            url = QStringLiteral("https://www.youtube.com/watch?v=") + id;
        item.sourceUri = url;
        const QJsonArray thumbs = obj.value(QStringLiteral("thumbnails")).toArray();
        if (!thumbs.isEmpty())
            item.thumbnailUrl = thumbs.last().toObject().value(QStringLiteral("url")).toString();
        out.append(item);
    }
    return out;
}

QList<MediaItem> ConnectorManager::parseYoutubeAtomFeed(const QByteArray &xmlBytes) {
    QList<MediaItem> out;
    QXmlStreamReader xml(xmlBytes);
    bool inEntry = false;
    MediaItem cur;
    QString channelName;
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isStartElement()) {
            const QString name = xml.name().toString();
            if (name == QStringLiteral("entry")) {
                inEntry = true;
                cur = MediaItem{};
                cur.connector = QStringLiteral("youtube");
                cur.creator = channelName;
            } else if (!inEntry && name == QStringLiteral("title")) {
                channelName = xml.readElementText().trimmed();
            } else if (inEntry && name == QStringLiteral("videoId")) {
                const QString vid = xml.readElementText().trimmed();
                if (!vid.isEmpty()) {
                    cur.id = QStringLiteral("yt-") + vid;
                    cur.sourceUri = QStringLiteral("https://www.youtube.com/watch?v=") + vid;
                }
            } else if (inEntry && name == QStringLiteral("title")) {
                cur.title = xml.readElementText().trimmed();
            } else if (inEntry && name == QStringLiteral("name")) {
                const QString author = xml.readElementText().trimmed();
                if (!author.isEmpty())
                    cur.creator = author;
            } else if (inEntry && name == QStringLiteral("thumbnail")) {
                const QString u = xml.attributes().value(QStringLiteral("url")).toString().trimmed();
                if (!u.isEmpty())
                    cur.thumbnailUrl = u;
            }
        } else if (xml.isEndElement() && xml.name() == QStringLiteral("entry")) {
            if (!cur.id.isEmpty() && !cur.title.isEmpty())
                out.append(cur);
            inEntry = false;
        }
    }
    return out;
}

QList<MediaItem> ConnectorManager::parseSepiaSearchJson(const QByteArray &jsonBytes) {
    QList<MediaItem> out;
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return out;
    for (const QJsonValue &v : doc.object().value(QStringLiteral("data")).toArray()) {
        const QJsonObject obj = v.toObject();
        const QString uuid = obj.value(QStringLiteral("uuid")).toString().trimmed();
        const QString title = obj.value(QStringLiteral("name")).toString().trimmed();
        const QJsonObject ch = obj.value(QStringLiteral("channel")).toObject();
        const QString host = ch.value(QStringLiteral("host")).toString().trimmed();
        if (uuid.isEmpty() || title.isEmpty() || host.isEmpty())
            continue;
        MediaItem item;
        item.id = QStringLiteral("pt-") + uuid;
        item.connector = QStringLiteral("peertube");
        item.title = title;
        item.creator = ch.value(QStringLiteral("displayName"))
                           .toString(ch.value(QStringLiteral("name")).toString(host));
        item.durationSec = obj.value(QStringLiteral("duration")).toInt(0);
        item.live = obj.value(QStringLiteral("isLive")).toBool(false);
        item.thumbnailUrl = obj.value(QStringLiteral("thumbnailUrl")).toString();
        item.sourceUri = QStringLiteral("https://%1/api/v1/videos/%2").arg(host, uuid);
        const QString chName = ch.value(QStringLiteral("name")).toString().trimmed();
        if (!chName.isEmpty())
            item.channelRef = QStringLiteral("https://%1/api/v1/video-channels/%2/videos").arg(host, chName);
        out.append(item);
    }
    return out;
}

QString ConnectorManager::pickPeerTubeStreamUrl(const QByteArray &videoJsonBytes) {
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(videoJsonBytes, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return QString();
    const QJsonObject obj = doc.object();
    // Prefer direct adaptive HLS master.m3u8 (streamingPlaylists[0].playlistUrl).
    for (const QJsonValue &v : obj.value(QStringLiteral("streamingPlaylists")).toArray()) {
        const QJsonObject pl = v.toObject();
        const QString hls = pl.value(QStringLiteral("playlistUrl")).toString().trimmed();
        if (hls.startsWith(QStringLiteral("https://")))
            return hls;
        for (const QJsonValue &fv : pl.value(QStringLiteral("files")).toArray()) {
            const QString fu = fv.toObject().value(QStringLiteral("fileUrl")).toString().trimmed();
            if (fu.startsWith(QStringLiteral("https://")))
                return fu;
        }
    }
    // Fallback to static web video files.
    for (const QJsonValue &fv : obj.value(QStringLiteral("files")).toArray()) {
        const QString fu = fv.toObject().value(QStringLiteral("fileUrl")).toString().trimmed();
        if (fu.startsWith(QStringLiteral("https://")))
            return fu;
    }
    return QString();
}

QList<MediaItem> ConnectorManager::parseArchiveSearchJson(const QByteArray &jsonBytes) {
    QList<MediaItem> out;
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return out;
    const QJsonArray docs = doc.object().value(QStringLiteral("response")).toObject().value(QStringLiteral("docs")).toArray();
    for (const QJsonValue &v : docs) {
        const QJsonObject obj = v.toObject();
        const QString ident = obj.value(QStringLiteral("identifier")).toString().trimmed();
        const QString title = obj.value(QStringLiteral("title")).toString().trimmed();
        if (ident.isEmpty() || title.isEmpty())
            continue;
        MediaItem item;
        item.id = QStringLiteral("ia-") + ident;
        item.connector = QStringLiteral("archive");
        item.title = title;
        const QJsonValue creatorVal = obj.value(QStringLiteral("creator"));
        if (creatorVal.isArray() && !creatorVal.toArray().isEmpty())
            item.creator = creatorVal.toArray().first().toString();
        else
            item.creator = creatorVal.toString(QStringLiteral("Internet Archive"));
        const QJsonValue colVal = obj.value(QStringLiteral("collection"));
        if (colVal.isArray() && !colVal.toArray().isEmpty())
            item.channelRef = colVal.toArray().first().toString();
        else if (colVal.isString())
            item.channelRef = colVal.toString();
        item.durationSec = parseRuntimeSeconds(obj.value(QStringLiteral("runtime")).toString());
        item.sourceUri = QStringLiteral("https://archive.org/details/") + ident;
        item.thumbnailUrl = QStringLiteral("https://archive.org/services/img/") + ident;
        item.live = false;
        out.append(item);
    }
    return out;
}

QString ConnectorManager::pickArchiveMp4FromMetadata(const QString &identifier, const QByteArray &jsonBytes) {
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return QString();
    const QJsonArray files = doc.object().value(QStringLiteral("files")).toArray();

    QString bestName;
    int bestScore = -1;
    for (const QJsonValue &v : files) {
        const QJsonObject f = v.toObject();
        const QString name = f.value(QStringLiteral("name")).toString();
        const QString format = f.value(QStringLiteral("format")).toString().toLower();
        const bool isMp4 = name.endsWith(QStringLiteral(".mp4"), Qt::CaseInsensitive)
                           || format.contains(QStringLiteral("mpeg4"));
        const bool isAltVideo = name.endsWith(QStringLiteral(".webm"), Qt::CaseInsensitive)
                                || name.endsWith(QStringLiteral(".mkv"), Qt::CaseInsensitive)
                                || name.endsWith(QStringLiteral(".mov"), Qt::CaseInsensitive)
                                || name.endsWith(QStringLiteral(".ogv"), Qt::CaseInsensitive);
        if (!isMp4 && !isAltVideo)
            continue;

        int score = isMp4 ? 10 : 4;
        if (name.contains(QStringLiteral("_512kb"), Qt::CaseInsensitive))
            score = 2; // Keep as last-resort fallback instead of failing completely
        else {
            if (format.contains(QStringLiteral("h.264")) || format.contains(QStringLiteral("mpeg4")))
                score += 20;
            if (name.contains(QStringLiteral("720")) || name.contains(QStringLiteral("1080")))
                score += 15;
            const qint64 sz = f.value(QStringLiteral("size")).toString().toLongLong();
            if (sz > 5 * 1024 * 1024)
                score += 5;
        }
        if (score > bestScore) {
            bestScore = score;
            bestName = name;
        }
    }
    if (bestName.isEmpty())
        return QString();
    const QString safeId = QString::fromUtf8(QUrl::toPercentEncoding(identifier));
    const QString encoded = QString::fromUtf8(QUrl::toPercentEncoding(bestName, "/"));
    return QStringLiteral("https://archive.org/download/%1/%2").arg(safeId, encoded);
}

QList<MediaItem> ConnectorManager::parseNasaSearchJson(const QByteArray &jsonBytes) {
    QList<MediaItem> out;
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return out;
    const QJsonArray items = doc.object().value(QStringLiteral("collection")).toObject().value(QStringLiteral("items")).toArray();
    for (const QJsonValue &v : items) {
        const QJsonObject entry = v.toObject();
        const QString href = entry.value(QStringLiteral("href")).toString().trimmed();
        const QJsonArray dataArr = entry.value(QStringLiteral("data")).toArray();
        if (href.isEmpty() || dataArr.isEmpty())
            continue;
        const QJsonObject d = dataArr.first().toObject();
        const QString nasaId = d.value(QStringLiteral("nasa_id")).toString().trimmed();
        const QString title = d.value(QStringLiteral("title")).toString().trimmed();
        if (nasaId.isEmpty() || title.isEmpty())
            continue;
        MediaItem item;
        item.id = QStringLiteral("nasa-") + nasaId;
        item.connector = QStringLiteral("nasa");
        item.title = title;
        item.creator = d.value(QStringLiteral("center")).toString(QStringLiteral("NASA"));
        item.sourceUri = href; // collection.json URL
        const QJsonArray links = entry.value(QStringLiteral("links")).toArray();
        if (!links.isEmpty())
            item.thumbnailUrl = links.first().toObject().value(QStringLiteral("href")).toString();
        out.append(item);
    }
    return out;
}

QString ConnectorManager::pickNasaMp4FromCollection(const QByteArray &collectionJsonBytes) {
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(collectionJsonBytes, &err);
    if (err.error != QJsonParseError::NoError || !doc.isArray())
        return QString();
    QString bestUrl;
    int bestScore = -1;
    for (const QJsonValue &v : doc.array()) {
        const QString u = v.toString().trimmed();
        if (!u.endsWith(QStringLiteral(".mp4"), Qt::CaseInsensitive))
            continue;
        if (!u.startsWith(QStringLiteral("https://")) && !u.startsWith(QStringLiteral("http://")))
            continue;
        int score = 10;
        if (u.contains(QStringLiteral("~orig"), Qt::CaseInsensitive) || u.contains(QStringLiteral("1080")))
            score += 20;
        else if (u.contains(QStringLiteral("~large"), Qt::CaseInsensitive) || u.contains(QStringLiteral("~medium"), Qt::CaseInsensitive))
            score += 15;
        if (u.startsWith(QStringLiteral("https://")))
            score += 5;
        if (score > bestScore) {
            bestScore = score;
            bestUrl = u;
        }
    }
    return bestUrl;
}

QList<MediaItem> ConnectorManager::parseCccSearchJson(const QByteArray &jsonBytes) {
    QList<MediaItem> out;
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return out;
    for (const QJsonValue &v : doc.object().value(QStringLiteral("events")).toArray()) {
        const QJsonObject ev = v.toObject();
        const QString guid = ev.value(QStringLiteral("guid")).toString().trimmed();
        const QString title = ev.value(QStringLiteral("title")).toString().trimmed();
        if (guid.isEmpty() || title.isEmpty())
            continue;
        QString bestMp4;
        for (const QJsonValue &rv : ev.value(QStringLiteral("recordings")).toArray()) {
            const QJsonObject rec = rv.toObject();
            const QString mime = rec.value(QStringLiteral("mime_type")).toString();
            const QString recUrl = rec.value(QStringLiteral("recording_url")).toString().trimmed();
            if (mime == QStringLiteral("video/mp4") && recUrl.startsWith(QStringLiteral("https://"))) {
                if (bestMp4.isEmpty() || rec.value(QStringLiteral("high_quality")).toBool(false))
                    bestMp4 = recUrl;
            }
        }
        MediaItem item;
        item.id = QStringLiteral("ccc-") + guid.left(16);
        item.connector = QStringLiteral("ccc");
        item.title = title;
        item.creator = ev.value(QStringLiteral("conference_title")).toString(QStringLiteral("media.ccc.de"));
        item.durationSec = ev.value(QStringLiteral("length")).toInt(0);
        item.thumbnailUrl = ev.value(QStringLiteral("thumb_url")).toString();
        item.sourceUri = ev.value(QStringLiteral("frontend_link")).toString(
            ev.value(QStringLiteral("url")).toString(bestMp4));
        item.playableUrl = bestMp4;
        if (!item.playableUrl.isEmpty() || !item.sourceUri.isEmpty())
            out.append(item);
    }
    return out;
}

QList<MediaItem> ConnectorManager::searchIptvOrgJson(const QByteArray &channelsJson, const QByteArray &streamsJson,
                                                     const QString &query, int limit) {
    QList<MediaItem> out;
    const QStringList terms = query.trimmed().toLower().split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    if (terms.isEmpty())
        return out;

    const QJsonArray channels = QJsonDocument::fromJson(channelsJson).array();
    const QJsonArray streams = QJsonDocument::fromJson(streamsJson).array();
    if (channels.isEmpty() || streams.isEmpty())
        return out;

    // Map channelId -> first HTTPS HLS stream URL.
    QHash<QString, QString> streamById;
    streamById.reserve(streams.size());
    for (const QJsonValue &sv : streams) {
        const QJsonObject s = sv.toObject();
        const QString cid = s.value(QStringLiteral("channel")).toString();
        const QString u = s.value(QStringLiteral("url")).toString().trimmed();
        if (!cid.isEmpty() && u.startsWith(QStringLiteral("https://")) && !streamById.contains(cid))
            streamById.insert(cid, u);
    }

    for (const QJsonValue &cv : channels) {
        if (out.size() >= limit)
            break;
        const QJsonObject c = cv.toObject();
        if (c.value(QStringLiteral("is_nsfw")).toBool(false))
            continue;
        const QString cid = c.value(QStringLiteral("id")).toString();
        const QString streamUrl = streamById.value(cid);
        if (streamUrl.isEmpty())
            continue;

        const QString name = c.value(QStringLiteral("name")).toString();
        const QString country = c.value(QStringLiteral("country")).toString();
        QStringList cats;
        for (const QJsonValue &catV : c.value(QStringLiteral("categories")).toArray())
            cats << catV.toString();
        const QString hay = (name + QLatin1Char(' ') + country + QLatin1Char(' ') + cats.join(QLatin1Char(' '))).toLower();

        bool allMatch = true;
        for (const QString &t : terms) {
            if (!hay.contains(t)) {
                allMatch = false;
                break;
            }
        }
        if (!allMatch)
            continue;

        MediaItem item;
        item.id = QStringLiteral("iptv-") + cid;
        item.connector = QStringLiteral("iptv_org");
        item.title = name;
        item.creator = cats.isEmpty() ? country : (country + QStringLiteral(" · ") + cats.first());
        item.thumbnailUrl = c.value(QStringLiteral("logo")).toString();
        item.sourceUri = streamUrl;
        item.playableUrl = streamUrl;
        item.live = true;
        out.append(item);
    }
    return out;
}

QList<MediaItem> ConnectorManager::scanLocalFolder(const QString &dirPath, const QString &query, int limit) {
    QList<MediaItem> out;
    if (dirPath.isEmpty() || !QDir(dirPath).exists())
        return out;
    const QStringList terms = query.trimmed().toLower().split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    QDirIterator it(dirPath, {QStringLiteral("*.mp4"), QStringLiteral("*.mkv"), QStringLiteral("*.webm"), QStringLiteral("*.mov")},
                    QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext() && out.size() < limit) {
        const QFileInfo fi(it.next());
        const QString lowerName = fi.completeBaseName().toLower();
        bool matches = terms.isEmpty();
        for (const QString &t : terms) {
            if (lowerName.contains(t)) {
                matches = true;
                break;
            }
        }
        if (!matches)
            continue;
        MediaItem item;
        item.id = QStringLiteral("local-%1").arg(qHash(fi.absoluteFilePath()));
        item.connector = QStringLiteral("local");
        item.title = fi.completeBaseName();
        item.creator = QStringLiteral("Local Library");
        item.sourceUri = QUrl::fromLocalFile(fi.absoluteFilePath()).toString();
        item.playableUrl = item.sourceUri;
        out.append(item);
    }
    return out;
}

QStringList ConnectorManager::approvedLocalMediaRoots(const QString &localMediaDir) {
    QStringList rawCandidates;
    if (!localMediaDir.trimmed().isEmpty())
        rawCandidates << localMediaDir.trimmed();
    const QString home = QDir::homePath();
    if (!home.isEmpty()) {
        rawCandidates << (home + QStringLiteral("/Media/djsquircle/sets"));
        rawCandidates << (home + QStringLiteral("/Media"));
        rawCandidates << (home + QStringLiteral("/Videos"));
    }
    const QString movies = QStandardPaths::writableLocation(QStandardPaths::MoviesLocation).trimmed();
    if (!movies.isEmpty())
        rawCandidates << movies;

    QStringList out;
    QSet<QString> seen;
    for (const QString &cand : rawCandidates) {
        const QFileInfo fi(cand);
        if (!fi.exists() || !fi.isDir())
            continue;
        const QString canon = fi.canonicalFilePath();
        if (canon.isEmpty() || seen.contains(canon))
            continue;
        seen.insert(canon);
        out.append(canon);
    }
    return out;
}

bool ConnectorManager::isFinishedLocalMaster(const QString &filePath, const QString &rootPath,
                                             const QSet<QString> &manifestMasterPaths) {
    const QFileInfo fi(filePath);
    if (!isVideoFileSuffix(fi.suffix()))
        return false;

    const QString canonFile = fi.exists() ? fi.canonicalFilePath() : QDir::cleanPath(filePath);
    const QString canonRoot = (!rootPath.isEmpty() && QFileInfo::exists(rootPath))
                                  ? QFileInfo(rootPath).canonicalFilePath()
                                  : QDir::cleanPath(rootPath);

    QString checkPath = canonFile;
    if (!canonRoot.isEmpty() && checkPath.startsWith(canonRoot + QLatin1Char('/')))
        checkPath = checkPath.mid(canonRoot.size() + 1);

    const QStringList parts = checkPath.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (parts.isEmpty())
        return false;

    // Inspect directory components (all except final filename).
    for (int i = 0; i < parts.size() - 1; ++i) {
        if (isExcludedLocalDirName(parts.at(i)))
            return false;
    }

    const QString fileName = parts.last();
    if (fileName.startsWith(QLatin1Char('.')))
        return false;

    const QString lowerBase = fi.completeBaseName().toLower();
    if (lowerBase.isEmpty() || isExcludedIntermediateFileName(lowerBase))
        return false;

    if (!canonFile.isEmpty() && manifestMasterPaths.contains(canonFile))
        return true;

    if (isExplicitMasterFileName(lowerBase))
        return true;

    // Allow top-level (or 1-level album subfolder) finished videos inside a Videos root.
    const int dirDepth = static_cast<int>(parts.size()) - 1;
    const QString rootName = canonRoot.isEmpty() ? QString() : QFileInfo(canonRoot).fileName().toLower();
    if (rootName == QStringLiteral("videos") && dirDepth <= 1)
        return true;
    if (canonRoot.isEmpty()) {
        const QString lowerFull = canonFile.toLower();
        const qsizetype vIdx = lowerFull.indexOf(QStringLiteral("/videos/"));
        if (vIdx >= 0) {
            const QString afterVideos = lowerFull.mid(vIdx + 8);
            if (afterVideos.count(QLatin1Char('/')) <= 1)
                return true;
        }
    }

    return false;
}

QList<LocalStudioMedia> ConnectorManager::scanLocalStudioLibrary(const QStringList &roots, const QString &query,
                                                                 int limit) {
    QList<LocalStudioMedia> out;
    if (limit <= 0)
        return out;

    const QStringList terms =
        query.trimmed().toLower().split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);

    QSet<QString> seenFiles;
    QSet<QString> visitedDirs;
    QStringList canonicalRoots;
    {
        QSet<QString> seenRoots;
        for (const QString &r : roots) {
            const QFileInfo rfi(r.trimmed());
            if (!rfi.exists() || !rfi.isDir())
                continue;
            const QString canon = rfi.canonicalFilePath();
            if (!canon.isEmpty() && !seenRoots.contains(canon)) {
                seenRoots.insert(canon);
                canonicalRoots.append(canon);
            }
        }
    }

    auto buildEntry = [](const QFileInfo &fi, const QString &canonFile, const QString &canonRoot) -> LocalStudioMedia {
        LocalStudioMedia entry;
        entry.filePath = canonFile;
        entry.rootPath = canonRoot;

        const QDir fileDir = fi.dir();
        const QString fileDirCanon = QFileInfo(fileDir.absolutePath()).canonicalFilePath();
        QDir setDirObj = fileDir;
        if (fileDir.dirName().compare(QStringLiteral("renders"), Qt::CaseInsensitive) == 0) {
            QDir parentDir = fileDir;
            if (parentDir.cdUp()) {
                const QString parentCanon = QFileInfo(parentDir.absolutePath()).canonicalFilePath();
                if (parentCanon == canonRoot || isPathWithinCanonicalRoot(parentCanon, canonRoot))
                    setDirObj = parentDir;
            }
        }
        const QString setDirCanon = QFileInfo(setDirObj.absolutePath()).canonicalFilePath();
        entry.setDir = setDirCanon.isEmpty() ? fileDirCanon : setDirCanon;
        entry.setSlug = QFileInfo(entry.setDir).fileName();

        // Load sibling and parent-level sidecar JSON (manifest.json / receipt.json / render-receipt.json).
        QJsonObject manifest = readJsonObjectFile(fileDirCanon + QStringLiteral("/manifest.json"));
        if (manifest.isEmpty() && !entry.setDir.isEmpty() && entry.setDir != fileDirCanon)
            manifest = readJsonObjectFile(entry.setDir + QStringLiteral("/manifest.json"));

        QJsonObject receipt = readJsonObjectFile(fileDirCanon + QStringLiteral("/receipt.json"));
        if (receipt.isEmpty())
            receipt = readJsonObjectFile(fileDirCanon + QStringLiteral("/render-receipt.json"));
        if (receipt.isEmpty() && !entry.setDir.isEmpty() && entry.setDir != fileDirCanon) {
            receipt = readJsonObjectFile(entry.setDir + QStringLiteral("/receipt.json"));
            if (receipt.isEmpty())
                receipt = readJsonObjectFile(entry.setDir + QStringLiteral("/render-receipt.json"));
        }

        const QJsonObject studioMeta = manifest.value(QStringLiteral("studioMeta")).toObject();
        const QString lowerCanon = canonFile.toLower();
        const bool underDjSquircle = lowerCanon.contains(QStringLiteral("/djsquircle/"))
                                     || !studioMeta.isEmpty()
                                     || manifest.value(QStringLiteral("hudBottomLeft"))
                                            .toString()
                                            .contains(QStringLiteral("DJ SQUIRCLE"), Qt::CaseInsensitive);
        entry.isStudioSet = underDjSquircle;

        QString title = firstNonEmptyString({
            manifest.value(QStringLiteral("title")).toString(),
            studioMeta.value(QStringLiteral("title")).toString(),
            receipt.value(QStringLiteral("title")).toString(),
        });
        if (title.isEmpty()) {
            const QString slugFallback =
                fi.completeBaseName().compare(QStringLiteral("master"), Qt::CaseInsensitive) == 0 && !entry.setSlug.isEmpty()
                    ? entry.setSlug
                    : fi.completeBaseName();
            title = humanizeLocalTitle(slugFallback);
        }

        QString creator = firstNonEmptyString({
            manifest.value(QStringLiteral("creator")).toString(),
            manifest.value(QStringLiteral("author")).toString(),
            studioMeta.value(QStringLiteral("creator")).toString(),
            receipt.value(QStringLiteral("creator")).toString(),
        });
        if (creator.isEmpty()) {
            creator = underDjSquircle ? QStringLiteral("DJ Squircle Media Studio · Local Omarchy")
                                      : QStringLiteral("Local Library");
        }

        int durationSec = 0;
        if (manifest.contains(QStringLiteral("durationSeconds")))
            durationSec = qRound(manifest.value(QStringLiteral("durationSeconds")).toDouble(0.0));
        else if (manifest.contains(QStringLiteral("durationSec")))
            durationSec = qRound(manifest.value(QStringLiteral("durationSec")).toDouble(0.0));
        else if (manifest.contains(QStringLiteral("duration")))
            durationSec = qRound(manifest.value(QStringLiteral("duration")).toDouble(0.0));
        else if (receipt.contains(QStringLiteral("durationSeconds")))
            durationSec = qRound(receipt.value(QStringLiteral("durationSeconds")).toDouble(0.0));

        entry.styleTheme = firstNonEmptyString({
            manifest.value(QStringLiteral("styleTheme")).toString(),
            studioMeta.value(QStringLiteral("styleTheme")).toString(),
            manifest.value(QStringLiteral("style")).toString(),
        });

        entry.wave = firstNonEmptyString({
            manifest.value(QStringLiteral("wave")).toString(),
            studioMeta.value(QStringLiteral("wave")).toString(),
        });
        if (entry.wave.isEmpty()) {
            static const QRegularExpression waveRe(QStringLiteral("(wave[-_]\\d+)"),
                                                   QRegularExpression::CaseInsensitiveOption);
            const QRegularExpressionMatch wm = waveRe.match(canonFile);
            if (wm.hasMatch())
                entry.wave = wm.captured(1).toLower();
        }

        entry.series = firstNonEmptyString({
            manifest.value(QStringLiteral("series")).toString(),
            studioMeta.value(QStringLiteral("series")).toString(),
            manifest.value(QStringLiteral("collection")).toString(),
            studioMeta.value(QStringLiteral("universePackId")).toString(),
            studioMeta.value(QStringLiteral("worldId")).toString(),
        });

        entry.collectionTag = firstNonEmptyString({
            studioMeta.value(QStringLiteral("genre")).toString(),
            manifest.value(QStringLiteral("genre")).toString(),
            manifest.value(QStringLiteral("hudTopRight")).toString(),
            receipt.value(QStringLiteral("setSlug")).toString(),
        });

        // Resolve thumbnail from manifest explicit path (if inside canonical root) or sibling poster/thumb/contact_sheet.
        QString thumbUrl;
        const QStringList thumbKeys = {
            QStringLiteral("outputPosterPath"),
            QStringLiteral("posterPath"),
            QStringLiteral("thumbnailPath"),
            QStringLiteral("outputContactSheetPath"),
        };
        for (const QString &tk : thumbKeys) {
            const QString candPath = manifest.value(tk).toString().trimmed();
            if (candPath.isEmpty())
                continue;
            const QFileInfo tfi(candPath);
            if (!tfi.exists() || !tfi.isFile() || !isImageFileSuffix(tfi.suffix()))
                continue;
            const QString tCanon = tfi.canonicalFilePath();
            if (isPathWithinCanonicalRoot(tCanon, canonRoot)) {
                thumbUrl = QUrl::fromLocalFile(tCanon).toString();
                break;
            }
        }
        if (thumbUrl.isEmpty())
            thumbUrl = findSiblingThumbnail(fileDirCanon, canonRoot);
        if (thumbUrl.isEmpty() && !entry.setDir.isEmpty() && entry.setDir != fileDirCanon)
            thumbUrl = findSiblingThumbnail(entry.setDir, canonRoot);

        const QByteArray pathHash =
            QCryptographicHash::hash(canonFile.toUtf8(), QCryptographicHash::Sha256).toHex().left(12);

        MediaItem item;
        item.id = QStringLiteral("local-") + QString::fromLatin1(pathHash);
        item.connector = QStringLiteral("local");
        item.title = title;
        item.creator = creator;
        item.durationSec = qMax(0, durationSec);
        item.thumbnailUrl = thumbUrl;
        item.sourceUri = QUrl::fromLocalFile(canonFile).toString();
        item.playableUrl = item.sourceUri;
        item.channelRef = entry.series.isEmpty() ? entry.setSlug : entry.series;
        item.live = false;
        entry.item = item;
        return entry;
    };

    std::function<void(const QString &, const QString &, int)> walkDir =
        [&](const QString &dirPath, const QString &canonRoot, int depth) {
            if (depth > 8)
                return;
            const QFileInfo dfi(dirPath);
            if (!dfi.exists() || !dfi.isDir())
                return;
            const QString canonDir = dfi.canonicalFilePath();
            if (canonDir.isEmpty())
                return;
            if (canonDir != canonRoot && !isPathWithinCanonicalRoot(canonDir, canonRoot))
                return;
            if (visitedDirs.contains(canonDir))
                return;
            visitedDirs.insert(canonDir);

            QSet<QString> manifestMasters;
            collectManifestMasterPaths(canonDir, canonRoot, &manifestMasters);
            QDir parentDir(canonDir);
            if (parentDir.cdUp()) {
                const QString parentCanon = QFileInfo(parentDir.absolutePath()).canonicalFilePath();
                if (parentCanon == canonRoot || isPathWithinCanonicalRoot(parentCanon, canonRoot))
                    collectManifestMasterPaths(parentCanon, canonRoot, &manifestMasters);
            }

            const QDir dir(canonDir);
            const QFileInfoList entries =
                dir.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::Readable, QDir::Name);
            for (const QFileInfo &efi : entries) {
                const QString name = efi.fileName();
                if (name.startsWith(QLatin1Char('.')))
                    continue;
                if (efi.isDir()) {
                    if (isExcludedLocalDirName(name))
                        continue;
                    walkDir(efi.absoluteFilePath(), canonRoot, depth + 1);
                    continue;
                }
                if (!efi.isFile() || !isVideoFileSuffix(efi.suffix()))
                    continue;
                const QString canonFile = efi.canonicalFilePath();
                if (canonFile.isEmpty() || seenFiles.contains(canonFile))
                    continue;
                if (!isPathWithinCanonicalRoot(canonFile, canonRoot))
                    continue;
                if (!isFinishedLocalMaster(canonFile, canonRoot, manifestMasters))
                    continue;

                LocalStudioMedia media = buildEntry(efi, canonFile, canonRoot);
                if (!terms.isEmpty()) {
                    const QString hay = (media.item.title + QLatin1Char(' ') + media.item.creator + QLatin1Char(' ')
                                         + media.setSlug + QLatin1Char(' ') + media.series + QLatin1Char(' ')
                                         + media.wave + QLatin1Char(' ') + media.styleTheme + QLatin1Char(' ')
                                         + media.collectionTag + QLatin1Char(' ') + efi.completeBaseName())
                                            .toLower();
                    bool allMatch = true;
                    for (const QString &t : terms) {
                        if (!hay.contains(t)) {
                            allMatch = false;
                            break;
                        }
                    }
                    if (!allMatch)
                        continue;
                }

                seenFiles.insert(canonFile);
                out.append(media);
            }
        };

    for (const QString &canonRoot : canonicalRoots)
        walkDir(canonRoot, canonRoot, 0);

    std::sort(out.begin(), out.end(), [](const LocalStudioMedia &a, const LocalStudioMedia &b) {
        return a.filePath < b.filePath;
    });
    if (out.size() > limit)
        out = out.mid(0, limit);
    return out;
}

QList<MediaItem> ConnectorManager::scanLocalStudioItems(const QStringList &roots, const QString &query, int limit) {
    const QList<LocalStudioMedia> discovered = scanLocalStudioLibrary(roots, query, limit);
    QList<MediaItem> items;
    items.reserve(discovered.size());
    for (const LocalStudioMedia &m : discovered)
        items.append(m.item);
    return items;
}

void ConnectorManager::searchIptvOrgAsync(const QString &query, int limit,
                                          std::function<void(const QList<MediaItem> &)> cb) {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    constexpr qint64 kCacheTtlMs = 24LL * 60 * 60 * 1000;

    if (!m_iptvChannelsCache.isEmpty() && !m_iptvStreamsCache.isEmpty()
        && (now - m_iptvCacheLoadedAtMs) < kCacheTtlMs) {
        cb(searchIptvOrgJson(m_iptvChannelsCache, m_iptvStreamsCache, query, limit));
        return;
    }

    // Try warm disk cache first (~/.cache/omarchytv/).
    const QString cacheDir = iptvCacheDir();
    const QString chPath = cacheDir + QStringLiteral("/iptv-org-channels.json");
    const QString stPath = cacheDir + QStringLiteral("/iptv-org-streams.json");
    const QFileInfo chFi(chPath);
    const QFileInfo stFi(stPath);
    if (chFi.exists() && stFi.exists()
        && chFi.lastModified().msecsTo(QDateTime::currentDateTime()) < kCacheTtlMs) {
        QFile f1(chPath), f2(stPath);
        if (f1.open(QIODevice::ReadOnly) && f2.open(QIODevice::ReadOnly)) {
            m_iptvChannelsCache = f1.readAll();
            m_iptvStreamsCache = f2.readAll();
            m_iptvCacheLoadedAtMs = now;
            cb(searchIptvOrgJson(m_iptvChannelsCache, m_iptvStreamsCache, query, limit));
            return;
        }
    }

    // Fetch both static JSON endpoints in parallel and cache locally.
    struct FetchPair {
        int remaining = 2;
        QByteArray ch;
        QByteArray st;
    };
    auto pair = std::make_shared<FetchPair>();
    auto onDone = [this, pair, chPath, stPath, query, limit, cb]() {
        if (--pair->remaining > 0)
            return;
        if (!pair->ch.isEmpty() && !pair->st.isEmpty()) {
            m_iptvChannelsCache = pair->ch;
            m_iptvStreamsCache = pair->st;
            m_iptvCacheLoadedAtMs = QDateTime::currentMSecsSinceEpoch();
            omarchy::fs::writeAtomicFile(chPath, pair->ch);
            omarchy::fs::writeAtomicFile(stPath, pair->st);
            cb(searchIptvOrgJson(m_iptvChannelsCache, m_iptvStreamsCache, query, limit));
        } else {
            cb({});
        }
    };

    auto fetchUrl = [this](const QString &url, std::function<void(const QByteArray &)> done) {
        QNetworkRequest req{QUrl(url)};
        req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUa));
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        req.setTransferTimeout(9000);
        QNetworkReply *reply = m_network.get(req);
        connect(reply, &QNetworkReply::finished, this, [reply, done = std::move(done)] {
            static constexpr qint64 kMaxIptvJsonBytes = 16 * 1024 * 1024;
            const QByteArray data = reply->error() == QNetworkReply::NoError ? reply->read(kMaxIptvJsonBytes) : QByteArray();
            reply->deleteLater();
            done(data);
        });
    };

    fetchUrl(QStringLiteral("https://iptv-org.github.io/api/channels.json"), [pair, onDone](const QByteArray &d) {
        pair->ch = d;
        onDone();
    });
    fetchUrl(QStringLiteral("https://iptv-org.github.io/api/streams.json"), [pair, onDone](const QByteArray &d) {
        pair->st = d;
        onDone();
    });
}

ConnectorManager::~ConnectorManager() {
    if (m_cacheSaveTimer.isActive()) {
        m_cacheSaveTimer.stop();
        saveUrlCacheNow();
    }
    m_ytDlpQueue.clear();
    m_inFlightResolves.clear();
    for (QProcess *proc : findChildren<QProcess *>()) {
        proc->disconnect(this);
        if (proc->state() != QProcess::NotRunning) {
            proc->kill();
            proc->waitForFinished(500);
        }
    }
}

bool ConnectorManager::isSafeYoutubeUrl(const QUrl &url) {
    if (!url.isValid() || !url.userInfo().isEmpty())
        return false;
    if (url.scheme().toLower() != QStringLiteral("https"))
        return false;
    QString host = url.host().toLower();
    while (host.endsWith(QLatin1Char('.')))
        host.chop(1);
    return host == QStringLiteral("youtube.com")
           || host == QStringLiteral("www.youtube.com")
           || host == QStringLiteral("m.youtube.com")
           || host == QStringLiteral("music.youtube.com")
           || host == QStringLiteral("youtu.be");
}

bool ConnectorManager::isSafePublicHttpsUrl(const QUrl &url) {
    if (!url.isValid() || !url.userInfo().isEmpty())
        return false;
    if (url.scheme().toLower() != QStringLiteral("https"))
        return false;
    return !isPrivateOrLoopbackHost(url.host());
}

bool ConnectorManager::isSafeLocalMediaUrl(const QString &urlStr, const QString &localMediaDir, bool localEnabled) {
    if (!localEnabled)
        return false;
    return isSafeLocalMediaUrl(urlStr, approvedLocalMediaRoots(localMediaDir), localEnabled);
}

bool ConnectorManager::isSafeLocalMediaUrl(const QString &urlStr, const QStringList &allowedRoots, bool localEnabled) {
    if (!localEnabled)
        return false;
    const QString trimmed = urlStr.trimmed();
    if (trimmed.isEmpty() || trimmed.contains(QLatin1Char('\0')))
        return false;
    const QUrl u(trimmed);
    if (!u.isValid() || !u.isLocalFile() || u.scheme().compare(QStringLiteral("file"), Qt::CaseInsensitive) != 0)
        return false;
    const QString localPath = u.toLocalFile();
    if (localPath.isEmpty() || localPath.contains(QLatin1Char('\0')))
        return false;
    // Explicitly reject path traversal segments before canonicalization.
    const QStringList rawSegments = localPath.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (rawSegments.contains(QStringLiteral("..")))
        return false;
    const QFileInfo fi(localPath);
    const QString canonFile = fi.canonicalFilePath();
    if (canonFile.isEmpty())
        return false;
    const QFileInfo canonFi(canonFile);
    if (!canonFi.exists() || !canonFi.isFile() || !isAllowedLocalMediaSuffix(canonFi.suffix()))
        return false;
    for (const QString &root : allowedRoots) {
        const QString r = root.trimmed();
        if (r.isEmpty())
            continue;
        const QFileInfo rfi(r);
        if (!rfi.exists() || !rfi.isDir())
            continue;
        const QString canonDir = rfi.canonicalFilePath();
        if (!canonDir.isEmpty() && canonDir != QStringLiteral("/") && canonFile.startsWith(canonDir + QLatin1Char('/')))
            return true;
    }
    return false;
}

void ConnectorManager::searchAsync(const QString &query, const QStringList &connectors, int limitPerSource,
                                   SearchCallback cb) {
    const QString trimmed = query.trimmed();
    if (trimmed.isEmpty()) {
        cb({}, QStringLiteral("Empty query"));
        return;
    }

    QStringList wanted = connectors;
    if (wanted.isEmpty()) {
        if (m_youtubeEnabled)
            wanted << QStringLiteral("youtube");
        if (m_peertubeEnabled)
            wanted << QStringLiteral("peertube");
        if (m_archiveEnabled)
            wanted << QStringLiteral("archive");
        if (m_nasaEnabled)
            wanted << QStringLiteral("nasa");
        if (m_cccEnabled)
            wanted << QStringLiteral("ccc");
        if (m_iptvOrgEnabled)
            wanted << QStringLiteral("iptv_org");
        if (m_localMediaEnabled)
            wanted << QStringLiteral("local");
    }

    struct FanoutState {
        int remaining = 0;
        QList<MediaItem> ytItems;
        QList<MediaItem> ptItems;
        QList<MediaItem> iaItems;
        QList<MediaItem> nasaItems;
        QList<MediaItem> cccItems;
        QList<MediaItem> iptvItems;
        QList<MediaItem> localItems;
        QStringList notes;
        SearchCallback cb;
    };
    auto state = std::make_shared<FanoutState>();
    state->cb = std::move(cb);

    auto finishOne = [state]() {
        if (state->remaining <= 0)
            return;
        if (--state->remaining > 0)
            return;
        const QList<MediaItem> merged = deduplicateAndInterleave({
            state->ytItems,
            state->ptItems,
            state->iaItems,
            state->nasaItems,
            state->cccItems,
            state->iptvItems,
            state->localItems,
        });
        if (state->cb)
            state->cb(merged, state->notes.join(QStringLiteral(" · ")));
    };

    const bool useYt = wanted.contains(QStringLiteral("youtube")) && m_youtubeEnabled;
    const bool usePt = wanted.contains(QStringLiteral("peertube")) && m_peertubeEnabled;
    const bool useIa = wanted.contains(QStringLiteral("archive")) && m_archiveEnabled;
    const bool useNasa = wanted.contains(QStringLiteral("nasa")) && m_nasaEnabled;
    const bool useCcc = wanted.contains(QStringLiteral("ccc")) && m_cccEnabled;
    const bool useIptv = wanted.contains(QStringLiteral("iptv_org")) && m_iptvOrgEnabled;
    const bool useLocal = wanted.contains(QStringLiteral("local")) && m_localMediaEnabled;

    if (useLocal) {
        const QList<MediaItem> studioItems =
            scanLocalStudioItems(approvedLocalMediaRoots(m_localMediaDir), trimmed, limitPerSource);
        const QList<MediaItem> folderItems = scanLocalFolder(m_localMediaDir, trimmed, limitPerSource);
        state->localItems = deduplicateAndInterleave({studioItems, folderItems}).mid(0, limitPerSource);
        if (!state->localItems.isEmpty())
            state->notes << QStringLiteral("Local (%1)").arg(state->localItems.size());
    }

    const QString ytDlpBin = useYt ? QStandardPaths::findExecutable(QStringLiteral("yt-dlp")) : QString();
    if (!ytDlpBin.isEmpty())
        ++state->remaining;
    if (usePt)
        ++state->remaining;
    if (useIa)
        ++state->remaining;
    if (useNasa)
        ++state->remaining;
    if (useCcc)
        ++state->remaining;
    if (useIptv)
        ++state->remaining;

    if (state->remaining == 0) {
        state->cb(state->localItems, state->notes.isEmpty() ? QStringLiteral("No connectors available") : state->notes.join(QStringLiteral(" · ")));
        return;
    }

    const int capped = qBound(1, limitPerSource, 10);

    // 1. YouTube (yt-dlp flat search)
    if (!ytDlpBin.isEmpty()) {
        auto *proc = new QProcess(this);
        auto *killTimer = new QTimer(proc);
        killTimer->setSingleShot(true);
        killTimer->setInterval(12000);
        connect(killTimer, &QTimer::timeout, proc, [proc] {
            if (proc->state() != QProcess::NotRunning)
                proc->kill();
        });
        // Only pass a raw URL to yt-dlp when it strictly matches the YouTube host allowlist.
        const QString searchExpr = isSafeYoutubeUrl(QUrl(trimmed))
                                       ? trimmed
                                       : QStringLiteral("ytsearch%1:%2").arg(capped).arg(trimmed);
        auto settled = std::make_shared<bool>(false);
        connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
                [proc, killTimer, state, finishOne, settled](int code, QProcess::ExitStatus status) {
                    killTimer->stop();
                    if (*settled)
                        return;
                    *settled = true;
                    const QByteArray out = proc->readAllStandardOutput().left(2 * 1024 * 1024);
                    proc->deleteLater();
                    if (status == QProcess::NormalExit && code == 0) {
                        state->ytItems = parseYtDlpFlatJsonLines(out);
                        if (!state->ytItems.isEmpty())
                            state->notes << QStringLiteral("YouTube (%1)").arg(state->ytItems.size());
                    }
                    finishOne();
                });
        connect(proc, &QProcess::errorOccurred, this, [proc, killTimer, finishOne, settled](QProcess::ProcessError err) {
            if (err != QProcess::FailedToStart || *settled)
                return;
            killTimer->stop();
            *settled = true;
            proc->deleteLater();
            finishOne();
        });
        killTimer->start();
        proc->start(ytDlpBin,
                    {QStringLiteral("--dump-json"), QStringLiteral("--flat-playlist"),
                     QStringLiteral("--no-warnings"), QStringLiteral("--ignore-errors"),
                     QStringLiteral("--playlist-end"), QString::number(capped),
                     QStringLiteral("--"), searchExpr});
    }

    // 2. PeerTube / SepiaSearch (federated open video + direct HLS)
    if (usePt) {
        QUrl url(QStringLiteral("https://sepiasearch.org/api/v1/search/videos"));
        QUrlQuery q;
        q.addQueryItem(QStringLiteral("search"), trimmed);
        q.addQueryItem(QStringLiteral("count"), QString::number(capped));
        q.addQueryItem(QStringLiteral("nsfw"), QStringLiteral("false"));
        url.setQuery(q);
        QNetworkRequest req(url);
        req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUa));
        req.setTransferTimeout(7000);
        QNetworkReply *reply = m_network.get(req);
        connect(reply, &QNetworkReply::finished, this, [reply, state, finishOne] {
            const QByteArray body = reply->error() == QNetworkReply::NoError ? reply->readAll() : QByteArray();
            reply->deleteLater();
            state->ptItems = parseSepiaSearchJson(body);
            if (!state->ptItems.isEmpty())
                state->notes << QStringLiteral("PeerTube (%1)").arg(state->ptItems.size());
            finishOne();
        });
    }

    // 3. Internet Archive open cinema
    if (useIa) {
        QUrl url(QStringLiteral("https://archive.org/advancedsearch.php"));
        QUrlQuery q;
        QString safeQ = trimmed;
        safeQ.replace(QLatin1Char('"'), QLatin1Char(' '));
        q.addQueryItem(QStringLiteral("q"), QStringLiteral("(%1) AND mediatype:(movies)").arg(safeQ));
        q.addQueryItem(QStringLiteral("fl[]"), QStringLiteral("identifier"));
        q.addQueryItem(QStringLiteral("fl[]"), QStringLiteral("title"));
        q.addQueryItem(QStringLiteral("fl[]"), QStringLiteral("creator"));
        q.addQueryItem(QStringLiteral("fl[]"), QStringLiteral("runtime"));
        q.addQueryItem(QStringLiteral("fl[]"), QStringLiteral("collection"));
        q.addQueryItem(QStringLiteral("rows"), QString::number(capped));
        q.addQueryItem(QStringLiteral("output"), QStringLiteral("json"));
        url.setQuery(q);
        QNetworkRequest req(url);
        req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUa));
        req.setTransferTimeout(7000);
        QNetworkReply *reply = m_network.get(req);
        connect(reply, &QNetworkReply::finished, this, [reply, state, finishOne] {
            const QByteArray body = reply->error() == QNetworkReply::NoError ? reply->readAll() : QByteArray();
            reply->deleteLater();
            state->iaItems = parseArchiveSearchJson(body);
            if (!state->iaItems.isEmpty())
                state->notes << QStringLiteral("Archive.org (%1)").arg(state->iaItems.size());
            finishOne();
        });
    }

    // 4. NASA Image & Video Library
    if (useNasa) {
        QUrl url(QStringLiteral("https://images-api.nasa.gov/search"));
        QUrlQuery q;
        q.addQueryItem(QStringLiteral("q"), trimmed);
        q.addQueryItem(QStringLiteral("media_type"), QStringLiteral("video"));
        q.addQueryItem(QStringLiteral("page_size"), QString::number(capped));
        url.setQuery(q);
        QNetworkRequest req(url);
        req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUa));
        req.setTransferTimeout(7000);
        QNetworkReply *reply = m_network.get(req);
        connect(reply, &QNetworkReply::finished, this, [reply, state, finishOne] {
            const QByteArray body = reply->error() == QNetworkReply::NoError ? reply->readAll() : QByteArray();
            reply->deleteLater();
            state->nasaItems = parseNasaSearchJson(body);
            if (!state->nasaItems.isEmpty())
                state->notes << QStringLiteral("NASA (%1)").arg(state->nasaItems.size());
            finishOne();
        });
    }

    // 5. media.ccc.de open tech/hacker/Linux talks
    if (useCcc) {
        QUrl url(QStringLiteral("https://api.media.ccc.de/public/events/search"));
        QUrlQuery q;
        q.addQueryItem(QStringLiteral("q"), trimmed);
        url.setQuery(q);
        QNetworkRequest req(url);
        req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUa));
        req.setTransferTimeout(7000);
        QNetworkReply *reply = m_network.get(req);
        connect(reply, &QNetworkReply::finished, this, [reply, capped, state, finishOne] {
            const QByteArray body = reply->error() == QNetworkReply::NoError ? reply->readAll() : QByteArray();
            reply->deleteLater();
            state->cccItems = parseCccSearchJson(body).mid(0, capped);
            if (!state->cccItems.isEmpty())
                state->notes << QStringLiteral("CCC (%1)").arg(state->cccItems.size());
            finishOne();
        });
    }

    // 6. iptv-org Legal Live Free-to-Air TV
    if (useIptv) {
        searchIptvOrgAsync(trimmed, capped, [state, finishOne](const QList<MediaItem> &res) {
            state->iptvItems = res;
            if (!state->iptvItems.isEmpty())
                state->notes << QStringLiteral("IPTV-org (%1)").arg(state->iptvItems.size());
            finishOne();
        });
    }
}

void ConnectorManager::expandFromSeedsAsync(const QList<MediaItem> &seeds, const QString &fallbackQuery,
                                            int targetNewItems, SearchCallback cb) {
    QSet<QString> existingKeys;
    QStringList ytChannelIds;
    QStringList ptChannelUrls;
    QStringList iaCollections;

    for (const MediaItem &m : seeds) {
        existingKeys.insert(m.canonicalKey());
        if (m.connector == QStringLiteral("youtube") && !m.channelRef.isEmpty() && ytChannelIds.size() < 2)
            ytChannelIds.append(m.channelRef);
        else if (m.connector == QStringLiteral("peertube") && !m.channelRef.isEmpty() && ptChannelUrls.size() < 2)
            ptChannelUrls.append(m.channelRef);
        else if (m.connector == QStringLiteral("archive") && !m.channelRef.isEmpty() && iaCollections.size() < 1)
            iaCollections.append(m.channelRef);
    }

    const bool hasSeedEdges = !ytChannelIds.isEmpty() || !ptChannelUrls.isEmpty() || !iaCollections.isEmpty();
    if (!hasSeedEdges) {
        // Fallback: broaden search across open connectors using playlist title/query.
        searchAsync(fallbackQuery.isEmpty() ? QStringLiteral("documentary visuals") : fallbackQuery, {}, 4,
                    [existingKeys, targetNewItems, cb = std::move(cb)](const QList<MediaItem> &res, const QString &note) {
                        QList<MediaItem> fresh = deduplicateAndInterleave({res}, existingKeys);
                        if (fresh.size() > targetNewItems)
                            fresh = fresh.mid(0, targetNewItems);
                        if (cb)
                            cb(fresh, note);
                    });
        return;
    }

    struct ExpandState {
        int remaining = 0;
        QList<QList<MediaItem>> buckets;
        QStringList notes;
        QSet<QString> exclude;
        int limit = 10;
        SearchCallback cb;
    };
    auto state = std::make_shared<ExpandState>();
    state->exclude = existingKeys;
    state->limit = qBound(2, targetNewItems, 20);
    state->cb = std::move(cb);

    auto finishOne = [state]() {
        if (--state->remaining > 0)
            return;
        QList<MediaItem> merged = deduplicateAndInterleave(state->buckets, state->exclude);
        if (merged.size() > state->limit)
            merged = merged.mid(0, state->limit);
        if (state->cb)
            state->cb(merged, state->notes.join(QStringLiteral(" · ")));
    };

    state->remaining = ytChannelIds.size() + ptChannelUrls.size() + iaCollections.size();

    // Depth-1 YouTube creator Atom RSS (zero API quota!)
    for (const QString &chId : ytChannelIds) {
        const QString safeCh = QString::fromLatin1(QUrl::toPercentEncoding(chId));
        QNetworkRequest req{QUrl(QStringLiteral("https://www.youtube.com/feeds/videos.xml?channel_id=") + safeCh)};
        req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUa));
        req.setTransferTimeout(7000);
        QNetworkReply *reply = m_network.get(req);
        connect(reply, &QNetworkReply::finished, this, [reply, state, finishOne] {
            const QByteArray xml = reply->error() == QNetworkReply::NoError ? reply->readAll() : QByteArray();
            reply->deleteLater();
            const QList<MediaItem> items = parseYoutubeAtomFeed(xml).mid(0, 6);
            if (!items.isEmpty()) {
                state->buckets.append(items);
                state->notes << QStringLiteral("YT RSS (%1)").arg(items.size());
            }
            finishOne();
        });
    }

    // Depth-1 PeerTube channel siblings
    for (const QString &ptUrl : ptChannelUrls) {
        const QUrl target(ptUrl + QStringLiteral("?count=6"));
        if (!isSafePublicHttpsUrl(target)) {
            finishOne();
            continue;
        }
        QNetworkRequest req{target};
        req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUa));
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        req.setTransferTimeout(7000);
        QNetworkReply *reply = m_network.get(req);
        connect(reply, &QNetworkReply::finished, this, [reply, state, finishOne] {
            const QByteArray body = reply->error() == QNetworkReply::NoError ? reply->readAll() : QByteArray();
            reply->deleteLater();
            const QList<MediaItem> items = parseSepiaSearchJson(body).mid(0, 6);
            if (!items.isEmpty()) {
                state->buckets.append(items);
                state->notes << QStringLiteral("PeerTube channel (%1)").arg(items.size());
            }
            finishOne();
        });
    }

    // Depth-1 Internet Archive collection siblings
    for (const QString &col : iaCollections) {
        QUrl url(QStringLiteral("https://archive.org/advancedsearch.php"));
        QUrlQuery q;
        q.addQueryItem(QStringLiteral("q"), QStringLiteral("collection:(%1) AND mediatype:(movies)").arg(col));
        q.addQueryItem(QStringLiteral("fl[]"), QStringLiteral("identifier"));
        q.addQueryItem(QStringLiteral("fl[]"), QStringLiteral("title"));
        q.addQueryItem(QStringLiteral("fl[]"), QStringLiteral("creator"));
        q.addQueryItem(QStringLiteral("fl[]"), QStringLiteral("runtime"));
        q.addQueryItem(QStringLiteral("rows"), QStringLiteral("6"));
        q.addQueryItem(QStringLiteral("output"), QStringLiteral("json"));
        url.setQuery(q);
        QNetworkRequest req(url);
        req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUa));
        req.setTransferTimeout(7000);
        QNetworkReply *reply = m_network.get(req);
        connect(reply, &QNetworkReply::finished, this, [reply, state, finishOne] {
            const QByteArray body = reply->error() == QNetworkReply::NoError ? reply->readAll() : QByteArray();
            reply->deleteLater();
            const QList<MediaItem> items = parseArchiveSearchJson(body);
            if (!items.isEmpty()) {
                state->buckets.append(items);
                state->notes << QStringLiteral("Archive collection (%1)").arg(items.size());
            }
            finishOne();
        });
    }
}

void ConnectorManager::invalidateCachedUrl(const QString &sourceUri) {
    if (!sourceUri.isEmpty() && m_urlCache.remove(sourceUri) > 0)
        scheduleUrlCacheSave();
}

qint64 ConnectorManager::extractStreamExpiryMs(const QUrl &url, qint64 nowMs, qint64 defaultTtlMs) {
    static constexpr qint64 kSafetyMarginMs = 10 * 60 * 1000;   // 10 min safety margin
    static constexpr qint64 kMinTtlMs = 5 * 60 * 1000;          // 5 min floor
    static constexpr qint64 kMaxSignedTtlMs = 330 * 60 * 1000;  // 5.5 hours cap

    const QString raw = url.toString(QUrl::FullyEncoded);
    qint64 expireSec = 0;

    // Match either query `?expire=1797...` / `&expire=1797...` or HLS path `/expire/1797.../`.
    static const QRegularExpression queryExpRe(QStringLiteral(R"((?:[?&]|%3F|%26)expire(?:=|%3D)(\d{9,12})(?:[&#%/]|$))"));
    static const QRegularExpression pathExpRe(QStringLiteral(R"(/expire/(\d{9,12})(?:/|$))"));
    QRegularExpressionMatch m = queryExpRe.match(raw);
    if (!m.hasMatch())
        m = pathExpRe.match(raw);
    if (m.hasMatch()) {
        bool ok = false;
        const qint64 parsed = m.captured(1).toLongLong(&ok);
        if (ok && parsed > 1700000000LL)
            expireSec = parsed;
    }

    if (expireSec > 0) {
        const qint64 rawExpMs = expireSec * 1000LL;
        const qint64 remaining = rawExpMs - nowMs - kSafetyMarginMs;
        if (remaining >= kMinTtlMs)
            return nowMs + qMin(remaining, kMaxSignedTtlMs);
        // Signed URL already near expiry — keep briefly so immediate playback uses it, then re-resolve.
        if (rawExpMs > nowMs + 30000)
            return rawExpMs - 30000;
    }
    return nowMs + qMax(kMinTtlMs, defaultTtlMs);
}

bool ConnectorManager::isPermanentYoutubeFailure(const QString &stderrText) {
    const QString s = stderrText.toLower();
    return s.contains(QStringLiteral("this video is unavailable"))
           || s.contains(QStringLiteral("video unavailable"))
           || s.contains(QStringLiteral("private video"))
           || s.contains(QStringLiteral("this video has been removed"))
           || s.contains(QStringLiteral("has been terminated"))
           || s.contains(QStringLiteral("join this channel to get access"))
           || s.contains(QStringLiteral("copyright claim"));
}

void ConnectorManager::pruneUrlCache(qint64 nowMs) {
    static constexpr int kMaxUrlCacheEntries = 512;
    for (auto it = m_urlCache.begin(); it != m_urlCache.end();) {
        if (it->expiresAtMs <= nowMs)
            it = m_urlCache.erase(it);
        else
            ++it;
    }
    while (m_urlCache.size() > kMaxUrlCacheEntries) {
        auto oldest = m_urlCache.begin();
        for (auto it = m_urlCache.begin(); it != m_urlCache.end(); ++it) {
            if (it->expiresAtMs < oldest->expiresAtMs)
                oldest = it;
        }
        m_urlCache.erase(oldest);
    }
}

void ConnectorManager::cacheResolvedUrl(const QString &key, const QUrl &url, qint64 defaultTtlMs) {
    if (key.isEmpty() || !url.isValid())
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 exp = extractStreamExpiryMs(url, now, defaultTtlMs);
    m_urlCache.insert(key, CachedUrl{url, exp, false, {}});
    pruneUrlCache(now);
    scheduleUrlCacheSave();
}

void ConnectorManager::cacheNegativeResult(const QString &key, const QString &reason, qint64 ttlMs) {
    if (key.isEmpty())
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    m_urlCache.insert(key, CachedUrl{QUrl(), now + ttlMs, true, reason});
    pruneUrlCache(now);
}

void ConnectorManager::loadUrlCache() {
    if (m_cacheDir.isEmpty())
        return;
    static constexpr qint64 kMaxLoadedTtlMs = 6LL * 60 * 60 * 1000;
    static constexpr int kMaxLoadedEntries = 512;
    const QString path = m_cacheDir + QStringLiteral("/url-cache.json");
    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile() || fi.isSymLink())
        return;
    // Enforce 0600 owner-only permissions on pre-existing cache file before trusting it.
    const QFileDevice::Permissions perms = fi.permissions();
    const QFileDevice::Permissions groupOther =
        QFileDevice::ReadGroup | QFileDevice::WriteGroup | QFileDevice::ExeGroup
        | QFileDevice::ReadOther | QFileDevice::WriteOther | QFileDevice::ExeOther;
    if (perms & groupOther)
        QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);

    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return;
    const QJsonDocument doc = QJsonDocument::fromJson(f.read(2 * 1024 * 1024));
    f.close();
    if (!doc.isObject())
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 maxExp = now + kMaxLoadedTtlMs;
    const QJsonObject root = doc.object();
    int loaded = 0;
    for (auto it = root.constBegin(); it != root.constEnd() && loaded < kMaxLoadedEntries; ++it) {
        if (!it.value().isObject())
            continue;
        const QJsonObject entry = it.value().toObject();
        const QUrl u(entry.value(QStringLiteral("url")).toString().trimmed());
        const qint64 rawExp = static_cast<qint64>(entry.value(QStringLiteral("expiresAtMs")).toDouble(0.0));
        const qint64 clampedExp = qMin(rawExp, maxExp);
        if (clampedExp > now + 30000 && isSafePublicHttpsUrl(u)) {
            m_urlCache.insert(it.key(), CachedUrl{u, clampedExp, false, {}});
            ++loaded;
        }
    }
    pruneUrlCache(now);
}

void ConnectorManager::scheduleUrlCacheSave() {
    if (m_cacheDir.isEmpty())
        return;
    if (!m_cacheSaveTimer.isActive())
        m_cacheSaveTimer.start();
}

void ConnectorManager::saveUrlCacheNow() const {
    if (m_cacheDir.isEmpty())
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QJsonObject root;
    for (auto it = m_urlCache.constBegin(); it != m_urlCache.constEnd(); ++it) {
        if (it->negative || it->expiresAtMs <= now + 30000 || !isSafePublicHttpsUrl(it->url))
            continue;
        root.insert(it.key(), QJsonObject{
                                  {QStringLiteral("url"), it->url.toString(QUrl::FullyEncoded)},
                                  {QStringLiteral("expiresAtMs"), static_cast<double>(it->expiresAtMs)},
                              });
    }
    omarchy::fs::writeAtomicFile(m_cacheDir + QStringLiteral("/url-cache.json"),
                                 QJsonDocument(root).toJson(QJsonDocument::Compact),
                                 /*ownerOnly=*/true);
}

void ConnectorManager::completeInFlight(const QString &key, bool ok, const QUrl &url, const QString &err) {
    const QList<PlaybackCallback> callbacks = m_inFlightResolves.take(key);
    for (const PlaybackCallback &cb : callbacks) {
        if (cb)
            cb(ok ? ResolveStatus::Ready : ResolveStatus::Failed, url, err);
    }
}

QStringList ConnectorManager::youtubeResolveArgs(const QString &sourceUri, int maxResolution, int tier) {
    // Tier 0 (Primary): `web_embedded` returns instant, ad-gate-free muxed H.264 + AAC HLS
    // up to 1080p that Qt6 Multimedia & LAN Cast receivers play natively with zero 403 errors.
    // Tier 1 (Fallback for embed-disabled videos): default client preferring m3u8 HLS first
    // over progressive `itag=18` MP4.
    if (tier == 0) {
        const QString fmt = QStringLiteral("best[height<=%1]/best").arg(maxResolution);
        return {QStringLiteral("--no-warnings"),
                QStringLiteral("--no-playlist"),
                QStringLiteral("--socket-timeout"),
                QStringLiteral("6"),
                QStringLiteral("--extractor-args"),
                QStringLiteral("youtube:player_client=web_embedded"),
                QStringLiteral("-g"),
                QStringLiteral("-f"),
                fmt,
                QStringLiteral("--"),
                sourceUri};
    }
    const QString fmt =
        QStringLiteral("best[protocol^=m3u8][height<=%1]/best[ext=mp4][height<=%1]/best[height<=%1]/best")
            .arg(maxResolution);
    return {QStringLiteral("--no-warnings"),
            QStringLiteral("--no-playlist"),
            QStringLiteral("--socket-timeout"),
            QStringLiteral("6"),
            QStringLiteral("--extractor-args"),
            QStringLiteral("youtube:player_client=web_embedded,tv_samsung,web"),
            QStringLiteral("-g"),
            QStringLiteral("-f"),
            fmt,
            QStringLiteral("--"),
            sourceUri};
}

void ConnectorManager::enqueueYoutubeResolve(const QString &ytDlpBin, const QString &sourceUri,
                                             ResolvePriority priority) {
    static constexpr int kMaxBackgroundQueue = 16;
    static constexpr int kHardQueueCap = 32;
    if (priority == ResolvePriority::Background && m_ytDlpQueue.size() >= kMaxBackgroundQueue) {
        completeInFlight(sourceUri, false, {}, QStringLiteral("Pre-warm queue saturated"));
        return;
    }
    while (m_ytDlpQueue.size() >= kHardQueueCap) {
        const PendingYtDlpJob dropped = m_ytDlpQueue.takeLast();
        completeInFlight(dropped.sourceUri, false, {}, QStringLiteral("Resolve queue saturated"));
    }
    PendingYtDlpJob job{ytDlpBin, sourceUri, priority};
    if (priority == ResolvePriority::Normal)
        m_ytDlpQueue.prepend(job);
    else
        m_ytDlpQueue.append(job);
    pumpYoutubeQueue();
}

void ConnectorManager::pumpYoutubeQueue() {
    static constexpr int kMaxConcurrentNormal = 3;
    static constexpr int kMaxConcurrentBackground = 2;
    while (!m_ytDlpQueue.isEmpty()) {
        const ResolvePriority nextPrio = m_ytDlpQueue.constFirst().priority;
        const int limit = (nextPrio == ResolvePriority::Normal) ? kMaxConcurrentNormal : kMaxConcurrentBackground;
        if (m_activeYtDlpCount >= limit)
            break;
        const PendingYtDlpJob job = m_ytDlpQueue.takeFirst();
        ++m_activeYtDlpCount;
        resolveYoutubeTierAsync(job.ytDlpBin, job.sourceUri, 0);
    }
}

void ConnectorManager::resolveYoutubeTierAsync(const QString &ytDlpBin, const QString &sourceUri, int tier) {
    auto *proc = new QProcess(this);
    auto *killTimer = new QTimer(proc);
    killTimer->setSingleShot(true);
    killTimer->setInterval(12000);
    connect(killTimer, &QTimer::timeout, proc, [proc] {
        if (proc->state() != QProcess::NotRunning)
            proc->kill();
    });

    auto settled = std::make_shared<bool>(false);
    auto finishSlot = [this]() {
        m_activeYtDlpCount = qMax(0, m_activeYtDlpCount - 1);
        pumpYoutubeQueue();
    };

    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, proc, killTimer, ytDlpBin, sourceUri, tier, settled, finishSlot](
                int code, QProcess::ExitStatus status) {
                killTimer->stop();
                if (*settled)
                    return;
                *settled = true;
                const QString out = QString::fromUtf8(proc->readAllStandardOutput().left(1024 * 1024)).trimmed();
                const QString err = QString::fromUtf8(proc->readAllStandardError().left(256 * 1024)).trimmed();
                proc->deleteLater();
                const QString firstLine = out.split(QLatin1Char('\n'), Qt::SkipEmptyParts).value(0).trimmed();
                if (status == QProcess::NormalExit && code == 0 && firstLine.startsWith(QStringLiteral("http"))) {
                    const QUrl resolved(firstLine);
                    if (isSafePublicHttpsUrl(resolved)) {
                        cacheResolvedUrl(sourceUri, resolved, 20 * 60 * 1000);
                        finishSlot();
                        completeInFlight(sourceUri, true, resolved, {});
                        return;
                    }
                    finishSlot();
                    completeInFlight(sourceUri, false, {}, QStringLiteral("Blocked unsafe resolved YouTube stream URL"));
                    return;
                }
                if (tier == 0 && !isPermanentYoutubeFailure(err)) {
                    // Embed-disabled or region-specific fallback: retry with multi-client Tier 1
                    // within the same concurrency slot.
                    resolveYoutubeTierAsync(ytDlpBin, sourceUri, 1);
                    return;
                }
                const QString cleanErr = err.isEmpty() ? QStringLiteral("Could not resolve YouTube stream") : err.left(180);
                if (isPermanentYoutubeFailure(err))
                    cacheNegativeResult(sourceUri, cleanErr, 15 * 60 * 1000);
                finishSlot();
                completeInFlight(sourceUri, false, {}, cleanErr);
            });
    connect(proc, &QProcess::errorOccurred, this,
            [this, proc, killTimer, sourceUri, settled, finishSlot](QProcess::ProcessError err) {
                if (err != QProcess::FailedToStart || *settled)
                    return;
                killTimer->stop();
                *settled = true;
                proc->deleteLater();
                finishSlot();
                completeInFlight(sourceUri, false, {}, QStringLiteral("yt-dlp process failed"));
            });
    killTimer->start();
    proc->start(ytDlpBin, youtubeResolveArgs(sourceUri, m_maxResolution, tier));
}

QString ConnectorManager::localMediaBlockedReason() const {
    if (!m_localMediaEnabled)
        return tr("Local media playback is disabled in Settings");
    const QString configured = m_localMediaDir.trimmed();
    const QString allowedRoot = !configured.isEmpty()
                                    ? configured
                                    : approvedLocalMediaRoots(m_localMediaDir).value(0, QStringLiteral("~/Videos"));
    return tr("Local file is outside allowed media folder (%1)").arg(allowedRoot);
}

void ConnectorManager::resolvePlayableUrlAsync(const MediaItem &item, ResolveCallback cb,
                                               ResolvePriority priority) {
    resolvePlaybackAsync(item, [cb = std::move(cb)](ResolveStatus status, const QUrl &url, const QString &err) {
        if (cb)
            cb(status == ResolveStatus::Ready, url, err);
    }, priority);
}

void ConnectorManager::resolvePlaybackAsync(const MediaItem &item, PlaybackCallback cb,
                                           ResolvePriority priority) {
    static constexpr qint64 kMaxMetadataBytes = 4 * 1024 * 1024;
    if (!item.playableUrl.isEmpty()) {
        if (item.playableUrl.startsWith(QStringLiteral("file://"), Qt::CaseInsensitive)) {
            if (isSafeLocalMediaUrl(item.playableUrl, m_localMediaDir, m_localMediaEnabled)) {
                cb(ResolveStatus::Ready, QUrl(item.playableUrl), {});
            } else {
                cb(ResolveStatus::PolicyBlocked, {}, localMediaBlockedReason());
            }
            return;
        }
        if (item.connector == QStringLiteral("iptv")
            || item.connector == QStringLiteral("iptv_org")
            || item.connector == QStringLiteral("ccc")) {
            const QUrl u(item.playableUrl);
            const QString s = u.scheme().toLower();
            if (u.isValid() && (s == QStringLiteral("https") || s == QStringLiteral("http"))
                && !isPrivateOrLoopbackHost(u.host())) {
                cb(ResolveStatus::Ready, u, {});
                return;
            }
        }
    }

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (auto it = m_urlCache.constFind(item.sourceUri); it != m_urlCache.constEnd() && it->expiresAtMs > now) {
        if (it->negative) {
            cb(ResolveStatus::Failed, {}, it->negativeReason);
            return;
        }
        cb(ResolveStatus::Ready, it->url, {});
        return;
    }

    // Coalesce duplicate in-flight resolutions for the exact same sourceUri!
    // If an interactive Normal request arrives for an already-queued Background warm job,
    // promote that job to the front of the yt-dlp queue immediately.
    if (!item.sourceUri.isEmpty()) {
        auto inflight = m_inFlightResolves.find(item.sourceUri);
        if (inflight != m_inFlightResolves.end()) {
            inflight->append(std::move(cb));
            if (priority == ResolvePriority::Normal) {
                for (int i = 0; i < m_ytDlpQueue.size(); ++i) {
                    if (m_ytDlpQueue.at(i).sourceUri == item.sourceUri) {
                        PendingYtDlpJob promoted = m_ytDlpQueue.takeAt(i);
                        promoted.priority = ResolvePriority::Normal;
                        m_ytDlpQueue.prepend(promoted);
                        pumpYoutubeQueue();
                        break;
                    }
                }
            }
            return;
        }
    }

    // 1. PeerTube /api/v1/videos/{uuid} -> direct HLS master.m3u8
    if (item.connector == QStringLiteral("peertube") && item.sourceUri.contains(QStringLiteral("/api/v1/videos/"))) {
        const QUrl ptTarget(item.sourceUri);
        if (!isSafePublicHttpsUrl(ptTarget)) {
            cb(ResolveStatus::Failed, {}, QStringLiteral("Blocked unsafe PeerTube URI"));
            return;
        }
        const QString key = item.sourceUri;
        m_inFlightResolves.insert(key, {std::move(cb)});
        QNetworkRequest req{ptTarget};
        req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUa));
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        req.setTransferTimeout(8000);
        QNetworkReply *reply = m_network.get(req);
        connect(reply, &QNetworkReply::finished, this, [this, reply, key] {
            const QByteArray body = reply->error() == QNetworkReply::NoError ? reply->read(kMaxMetadataBytes) : QByteArray();
            reply->deleteLater();
            const QString stream = pickPeerTubeStreamUrl(body);
            const QUrl resolved(stream);
            if (stream.isEmpty() || !isSafePublicHttpsUrl(resolved)) {
                completeInFlight(key, false, {}, QStringLiteral("Could not resolve PeerTube HLS stream"));
                return;
            }
            cacheResolvedUrl(key, resolved, 6 * 60 * 60 * 1000);
            completeInFlight(key, true, resolved, {});
        });
        return;
    }

    // 2. NASA collection.json -> direct MP4
    if (item.connector == QStringLiteral("nasa") && item.sourceUri.endsWith(QStringLiteral(".json"))) {
        const QUrl nasaTarget(item.sourceUri);
        const QString host = nasaTarget.host().toLower();
        if (!nasaTarget.isValid() || nasaTarget.scheme().toLower() != QStringLiteral("https")
            || !(host == QStringLiteral("nasa.gov") || host.endsWith(QStringLiteral(".nasa.gov")))) {
            cb(ResolveStatus::Failed, {}, QStringLiteral("Blocked unsafe NASA URI"));
            return;
        }
        const QString key = item.sourceUri;
        m_inFlightResolves.insert(key, {std::move(cb)});
        QNetworkRequest req{nasaTarget};
        req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUa));
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        req.setTransferTimeout(8000);
        QNetworkReply *reply = m_network.get(req);
        connect(reply, &QNetworkReply::finished, this, [this, reply, key] {
            const QByteArray body = reply->error() == QNetworkReply::NoError ? reply->read(kMaxMetadataBytes) : QByteArray();
            reply->deleteLater();
            const QString mp4 = pickNasaMp4FromCollection(body);
            const QUrl resolved(mp4);
            if (mp4.isEmpty() || !isSafePublicHttpsUrl(resolved)) {
                completeInFlight(key, false, {}, QStringLiteral("No playable MP4 found in NASA collection"));
                return;
            }
            cacheResolvedUrl(key, resolved, 6 * 60 * 60 * 1000);
            completeInFlight(key, true, resolved, {});
        });
        return;
    }

    // 3. YouTube just-in-time single-stream resolution via multi-tier yt-dlp
    //    (Tier 0: web_embedded 1080p H.264+AAC HLS; Tier 1: default HLS/MP4 fallback).
    const QUrl srcUrl(item.sourceUri);
    if (item.connector == QStringLiteral("youtube") || isSafeYoutubeUrl(srcUrl)) {
        if (!isSafeYoutubeUrl(srcUrl)) {
            cb(ResolveStatus::Failed, {}, QStringLiteral("Invalid YouTube source URI"));
            return;
        }
        const QString ytDlpBin = findYtDlpExecutable();
        if (ytDlpBin.isEmpty()) {
            cb(ResolveStatus::Failed, {}, QStringLiteral("yt-dlp not installed"));
            return;
        }
        const QString key = item.sourceUri;
        m_inFlightResolves.insert(key, {std::move(cb)});
        enqueueYoutubeResolve(ytDlpBin, key, priority);
        return;
    }

    // 4. Internet Archive metadata -> direct MP4 resolution
    const QString srcHost = srcUrl.host().toLower();
    if (item.connector == QStringLiteral("archive")
        || ((srcHost == QStringLiteral("archive.org") || srcHost.endsWith(QStringLiteral(".archive.org")))
            && srcUrl.path().contains(QStringLiteral("/details/")))) {
        const QString marker = QStringLiteral("/details/");
        const qsizetype idx = item.sourceUri.indexOf(marker);
        const QString ident = idx >= 0 ? item.sourceUri.mid(idx + marker.size()).section(QLatin1Char('/'), 0, 0) : item.id.mid(3);
        const QString safeIdent = QString::fromLatin1(QUrl::toPercentEncoding(ident));
        if (safeIdent.isEmpty()) {
            cb(ResolveStatus::Failed, {}, QStringLiteral("Invalid Internet Archive identifier"));
            return;
        }
        const QString key = item.sourceUri;
        m_inFlightResolves.insert(key, {std::move(cb)});
        QNetworkRequest req{QUrl(QStringLiteral("https://archive.org/metadata/") + safeIdent)};
        req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUa));
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        req.setTransferTimeout(8000);
        QNetworkReply *reply = m_network.get(req);
        connect(reply, &QNetworkReply::finished, this, [this, reply, ident, key] {
            const QByteArray body = reply->error() == QNetworkReply::NoError ? reply->read(kMaxMetadataBytes) : QByteArray();
            const bool ok = (reply->error() == QNetworkReply::NoError);
            reply->deleteLater();
            if (!ok) {
                completeInFlight(key, false, {}, QStringLiteral("Could not fetch Internet Archive metadata"));
                return;
            }
            const QString mp4 = pickArchiveMp4FromMetadata(ident, body);
            const QUrl resolved(mp4);
            if (mp4.isEmpty() || !isSafePublicHttpsUrl(resolved)) {
                completeInFlight(key, false, {}, QStringLiteral("No playable MP4 found in Archive item"));
                return;
            }
            cacheResolvedUrl(key, resolved, 6 * 60 * 60 * 1000);
            completeInFlight(key, true, resolved, {});
        });
        return;
    }

    if (!item.sourceUri.isEmpty()) {
        if (item.sourceUri.startsWith(QStringLiteral("file://"), Qt::CaseInsensitive)) {
            if (isSafeLocalMediaUrl(item.sourceUri, m_localMediaDir, m_localMediaEnabled))
                cb(ResolveStatus::Ready, QUrl(item.sourceUri), {});
            else
                cb(ResolveStatus::PolicyBlocked, {}, localMediaBlockedReason());
            return;
        }
        const QString s = srcUrl.scheme().toLower();
        if (srcUrl.isValid() && (s == QStringLiteral("https") || s == QStringLiteral("http"))
            && !isPrivateOrLoopbackHost(srcUrl.host())) {
            cb(ResolveStatus::Ready, srcUrl, {});
            return;
        }
        cb(ResolveStatus::Failed, {}, QStringLiteral("Blocked unsupported stream URI scheme"));
    } else {
        cb(ResolveStatus::Failed, {}, QStringLiteral("Item has no stream URL"));
    }
}

void ConnectorManager::probeStreamAsync(const QString &url, ProbeCallback cb) {
    const QUrl parsed(url.trimmed());
    if (!parsed.isValid()) {
        cb(false, 0, {});
        return;
    }
    if (parsed.isLocalFile()) {
        const bool ok = isSafeLocalMediaUrl(url, m_localMediaDir, m_localMediaEnabled);
        cb(ok, ok ? 200 : 403, ok ? QStringLiteral("application/octet-stream") : QString());
        return;
    }
    const QString scheme = parsed.scheme().toLower();
    if ((scheme != QStringLiteral("https") && scheme != QStringLiteral("http"))
        || isPrivateOrLoopbackHost(parsed.host())) {
        cb(false, 0, {});
        return;
    }
    QNetworkRequest req{parsed};
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUa));
    req.setTransferTimeout(5000);
    QNetworkReply *reply = m_network.head(req);
    connect(reply, &QNetworkReply::finished, this, [reply, cb] {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QString ct = reply->header(QNetworkRequest::ContentTypeHeader).toString();
        const bool ok = (reply->error() == QNetworkReply::NoError && status >= 200 && status < 400);
        reply->deleteLater();
        cb(ok, status, ct);
    });
}

#pragma once

#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QNetworkAccessManager>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>
#include <functional>

struct MediaItem {
    QString id;
    QString connector; // "youtube", "peertube", "archive", "nasa", "ccc", "iptv_org", "iptv", "partner", "local"
    QString title;
    QString creator;
    int durationSec = 0;
    QString thumbnailUrl;
    QString sourceUri;
    QString playableUrl;
    QString channelRef; // Optional creator/channel handle or ID for recursive expansion
    bool live = false;

    QJsonObject toJson() const;
    static MediaItem fromJson(const QJsonObject &obj);
    QVariantMap toVariantMap() const;
    QString canonicalKey() const;
};

struct LocalStudioMedia {
    MediaItem item;
    QString filePath;      // Canonical local absolute path
    QString rootPath;      // Canonical root directory under which this file was found
    QString setDir;        // Set directory (parent of renders/ or file directory)
    QString setSlug;       // Set folder slug
    QString styleTheme;    // Sidecar style theme (e.g. "swiss")
    QString wave;          // Sidecar or inferred wave tag (e.g. "wave-01")
    QString series;        // Sidecar series / collection / universePackId tag
    QString collectionTag; // Additional genre/world/collection metadata
    bool isStudioSet = false;
};

struct SmartChannel {
    QString id;
    QString title;
    QString subtitle;
    QString description;
    QString genre;
    QString mood;
    QString curatorNote;
    QString folder;
    QStringList tags;
    QString playMode = QStringLiteral("sequential"); // "sequential", "shuffle", "loop"
    QString query;
    QStringList connectors;
    QList<MediaItem> items;
    int cursor = 0;
    bool featured = false;
    int featuredRank = 0;
    QString communityId;
    QString communitySlug;
    QString updatedAt;

    QJsonObject toJson() const;
    static SmartChannel fromJson(const QJsonObject &obj);
    QVariantMap toVariantMap() const;
    int totalDurationSec() const;
};

// Parallel open & configurable content connector manager:
// - YouTube (`yt-dlp` flat search + Atom RSS + JIT stream resolution)
// - PeerTube / SepiaSearch (keyless federated search + direct HLS master.m3u8)
// - Internet Archive (`archive.org` JSON API + MP4 metadata resolver)
// - NASA Image & Video Library (`images-api.nasa.gov` -> 1080p/4K MP4)
// - media.ccc.de (`api.media.ccc.de` -> open tech/Linux conference talks)
// - iptv-org (`iptv-org.github.io/api` cached local index of legal Free-to-Air HLS TV)
// - Local Media Library (`~/Videos` or configured directory)
class ConnectorManager : public QObject {
    Q_OBJECT
public:
    using SearchCallback = std::function<void(const QList<MediaItem> &results, const QString &summaryNote)>;
    enum class ResolveStatus { Ready, Failed, PolicyBlocked };
    using PlaybackCallback = std::function<void(ResolveStatus, const QUrl &, const QString &)>;
    using ResolveCallback = std::function<void(bool ok, const QUrl &playableUrl, const QString &error)>;
    using ProbeCallback = std::function<void(bool ok, int httpStatus, const QString &contentType)>;

    enum class ResolvePriority {
        Normal = 0,     // Interactive playback / user click
        Background = 1, // Speculative pre-warming (bounded concurrency, never starves Normal)
    };

    explicit ConnectorManager(QObject *parent = nullptr);
    ~ConnectorManager() override;

    void setCacheDir(const QString &dirPath);
    QString cacheDir() const { return m_cacheDir; }
    int cachedUrlCount() const { return static_cast<int>(m_urlCache.size()); }
    bool hasWarmUrl(const QString &sourceUri) const;

    bool youtubeEnabled() const { return m_youtubeEnabled; }
    bool peertubeEnabled() const { return m_peertubeEnabled; }
    bool archiveEnabled() const { return m_archiveEnabled; }
    bool nasaEnabled() const { return m_nasaEnabled; }
    bool cccEnabled() const { return m_cccEnabled; }
    bool iptvOrgEnabled() const { return m_iptvOrgEnabled; }
    bool localMediaEnabled() const { return m_localMediaEnabled; }
    QString localMediaDir() const { return m_localMediaDir; }
    int maxResolution() const { return m_maxResolution; }

    void setYoutubeEnabled(bool on) { m_youtubeEnabled = on; }
    void setPeertubeEnabled(bool on) { m_peertubeEnabled = on; }
    void setArchiveEnabled(bool on) { m_archiveEnabled = on; }
    void setNasaEnabled(bool on) { m_nasaEnabled = on; }
    void setCccEnabled(bool on) { m_cccEnabled = on; }
    void setIptvOrgEnabled(bool on) { m_iptvOrgEnabled = on; }
    void setLocalMediaEnabled(bool on) { m_localMediaEnabled = on; }
    void setLocalMediaDir(const QString &dir) { m_localMediaDir = dir; }
    void setMaxResolution(int height) { m_maxResolution = qBound(360, height, 2160); }
    QString localMediaBlockedReason() const;

    QVariantMap statusMap() const;

    void searchAsync(const QString &query, const QStringList &connectors, int limitPerSource, SearchCallback cb);
    void expandFromSeedsAsync(const QList<MediaItem> &seeds, const QString &fallbackQuery, int targetNewItems,
                              SearchCallback cb);
    void resolvePlayableUrlAsync(const MediaItem &item, ResolveCallback cb,
                                 ResolvePriority priority = ResolvePriority::Normal);
    void resolvePlaybackAsync(const MediaItem &item, PlaybackCallback cb,
                              ResolvePriority priority = ResolvePriority::Normal);
    void invalidateCachedUrl(const QString &sourceUri);
    void probeStreamAsync(const QString &url, ProbeCallback cb);

    // Pure deterministic parsers exposed for offline unit testing.
    static QStringList youtubeResolveArgs(const QString &sourceUri, int maxResolution, int tier);
    static qint64 extractStreamExpiryMs(const QUrl &url, qint64 nowMs, qint64 defaultTtlMs);
    static bool isPermanentYoutubeFailure(const QString &stderrText);
    static QList<MediaItem> parseYtDlpFlatJsonLines(const QByteArray &ndjson);
    static QList<MediaItem> parseYoutubeAtomFeed(const QByteArray &xmlBytes);
    static QList<MediaItem> parseSepiaSearchJson(const QByteArray &jsonBytes);
    static QString pickPeerTubeStreamUrl(const QByteArray &videoJsonBytes);
    static QList<MediaItem> parseArchiveSearchJson(const QByteArray &jsonBytes);
    static QString pickArchiveMp4FromMetadata(const QString &identifier, const QByteArray &jsonBytes);
    static QList<MediaItem> parseNasaSearchJson(const QByteArray &jsonBytes);
    static QString pickNasaMp4FromCollection(const QByteArray &collectionJsonBytes);
    static QList<MediaItem> parseCccSearchJson(const QByteArray &jsonBytes);
    static QList<MediaItem> searchIptvOrgJson(const QByteArray &channelsJson, const QByteArray &streamsJson,
                                              const QString &query, int limit = 8);
    static QList<MediaItem> scanLocalFolder(const QString &dirPath, const QString &query, int limit = 12);
    static QStringList approvedLocalMediaRoots(const QString &localMediaDir = {});
    static bool isFinishedLocalMaster(const QString &filePath, const QString &rootPath = {},
                                      const QSet<QString> &manifestMasterPaths = {});
    static QList<LocalStudioMedia> scanLocalStudioLibrary(const QStringList &roots, const QString &query = {},
                                                          int limit = 200);
    static QList<MediaItem> scanLocalStudioItems(const QStringList &roots, const QString &query = {},
                                                 int limit = 200);
    static QList<MediaItem> deduplicateAndInterleave(const QList<QList<MediaItem>> &buckets,
                                                     const QSet<QString> &excludeKeys = {});
    static bool isSafeYoutubeUrl(const QUrl &url);
    static bool isSafePublicHttpsUrl(const QUrl &url);
    static bool isSafeLocalMediaUrl(const QString &urlStr, const QString &localMediaDir, bool localEnabled);
    static bool isSafeLocalMediaUrl(const QString &urlStr, const QStringList &allowedRoots, bool localEnabled);

private:
    struct CachedUrl {
        QUrl url;
        qint64 expiresAtMs = 0;
        bool negative = false;
        QString negativeReason;
    };

    struct PendingYtDlpJob {
        QString ytDlpBin;
        QString sourceUri;
        ResolvePriority priority = ResolvePriority::Normal;
    };

    void searchIptvOrgAsync(const QString &query, int limit, std::function<void(const QList<MediaItem> &)> cb);
    void resolveYoutubeTierAsync(const QString &ytDlpBin, const QString &sourceUri, int tier);
    void enqueueYoutubeResolve(const QString &ytDlpBin, const QString &sourceUri, ResolvePriority priority);
    void pumpYoutubeQueue();
    void completeInFlight(const QString &key, bool ok, const QUrl &url, const QString &err);
    void cacheResolvedUrl(const QString &key, const QUrl &url, qint64 defaultTtlMs);
    void cacheNegativeResult(const QString &key, const QString &reason, qint64 ttlMs);
    void pruneUrlCache(qint64 nowMs);
    void loadUrlCache();
    void scheduleUrlCacheSave();
    void saveUrlCacheNow() const;
    QString findYtDlpExecutable() const;

    QNetworkAccessManager m_network;
    QHash<QString, CachedUrl> m_urlCache;
    QHash<QString, QList<PlaybackCallback>> m_inFlightResolves;
    QList<PendingYtDlpJob> m_ytDlpQueue;
    int m_activeYtDlpCount = 0;
    QString m_cacheDir;
    QTimer m_cacheSaveTimer;
    mutable QString m_cachedYtDlpPath;
    mutable bool m_ytDlpProbed = false;
    QByteArray m_iptvChannelsCache;
    QByteArray m_iptvStreamsCache;
    qint64 m_iptvCacheLoadedAtMs = 0;

    bool m_youtubeEnabled = true;
    bool m_peertubeEnabled = true;
    bool m_archiveEnabled = true;
    bool m_nasaEnabled = true;
    bool m_cccEnabled = true;
    bool m_iptvOrgEnabled = true;
    bool m_localMediaEnabled = true;
    QString m_localMediaDir;
    int m_maxResolution = 1080;
};

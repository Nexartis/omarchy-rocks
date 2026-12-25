#include "backend.h"

#include <QClipboard>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHostInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QUrlQuery>
#include <algorithm>
#include <memory>

#include "linked_playlist_manager.h"
#include "platform/app_identity.h"
#include "platform/fs_util.h"
#include "playlist_codec.h"

namespace {

constexpr const char *kDefaultOrigin = "https://www.musicvideochannel.ai";
constexpr const char *kSessionPath = "/api/omarchy/v1/session";
constexpr const char *kEnrollStartPath = "/api/omarchy/v1/enroll/start";
constexpr const char *kEnrollPollPath = "/api/omarchy/v1/enroll/poll";
constexpr const char *kEnrollRevokePath = "/api/omarchy/v1/enroll/revoke";
constexpr const char *kNowPlayingPath = "/api/broadcasts/schedule/weekly/now-playing";
constexpr const char *kWeeklySchedulePath = "/api/broadcasts/schedule/weekly";
constexpr const char *kUserAgent = "OmarchyTV/2.4.0 (OmarchyRocks/2.4.0; Linux)";
constexpr const char *kAppVersion = "2.4.0";
constexpr int kRequestTimeoutMs = 8000;
constexpr qint64 kRebootstrapDebounceMs = 3000;
constexpr int kMaxMvcRetries = 2;
constexpr qint64 kWeeklyScheduleTtlMs = 900000; // 15 minutes (487 KB uncached endpoint)
constexpr int kMaxUndoDepth = 20;

bool isLoopbackHttp(const QString &url) {
    static const QRegularExpression re("^http://(127\\.0\\.0\\.1|localhost)(:\\d+)?(/.*)?$",
                                       QRegularExpression::CaseInsensitiveOption);
    return re.match(url).hasMatch();
}

bool isSafeStreamUrl(const QString &url) {
    if (url.isEmpty() || url.contains(' ') || url.contains('\n') || url.contains('\r'))
        return false;
    return url.startsWith("https://", Qt::CaseInsensitive) || isLoopbackHttp(url);
}

QString randomHex32() {
    QByteArray bytes(16, Qt::Uninitialized);
    for (int i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<char>(QRandomGenerator::system()->generate() & 0xff);
    return QString::fromLatin1(bytes.toHex());
}

QString slugifyId(const QString &title) {
    QString slug = title.toLower().trimmed();
    static const QRegularExpression nonAlnum(QStringLiteral("[^a-z0-9]+"));
    slug.replace(nonAlnum, QStringLiteral("-"));
    while (slug.startsWith(QLatin1Char('-')))
        slug.remove(0, 1);
    while (slug.endsWith(QLatin1Char('-')))
        slug.chop(1);
    if (slug.isEmpty())
        slug = QStringLiteral("channel");
    return QStringLiteral("smart-") + slug.left(36);
}

void backupCorruptJsonFile(const QString &path) {
    if (!QFileInfo::exists(path))
        return;
    const QString backupPath = path + QStringLiteral(".corrupt-%1").arg(QDateTime::currentSecsSinceEpoch());
    QFile::rename(path, backupPath);
}

} // namespace

Backend::Backend(const QString &configDir, QObject *parent)
    : QObject(parent),
      m_configDir(configDir.isEmpty()
                      ? omarchy::fs::xdgConfigDir(AppIdentity{}.configFolder)
                      : configDir),
      m_deviceIdentity(configDir.isEmpty() ? QString() : configDir),
      m_ocmeClient(&m_network, QString()),
      m_guidePoller(&m_network) {
    m_filterModel.setSourceModel(&m_channelModel);
    QString cacheDir;
    if (configDir.isEmpty()) {
        cacheDir = omarchy::fs::xdgCacheDir(AppIdentity{}.appId);
    } else {
        cacheDir = m_configDir + QStringLiteral("/cache");
    }
    m_connectors.setCacheDir(cacheDir);
    m_ocmeClient.setCacheFilePath(cacheDir + QStringLiteral("/ocme-directory.json"));
    m_tvId = loadOrCreateTvId();
    loadConfig();
    loadEnrollment();
    loadSmartChannels();
    loadWatchHistory();
    if (m_mvcOrigin.isEmpty()) {
        const QString envOrigin = AppIdentity{}.readEnv(
            QStringLiteral("ORIGIN"), {QStringLiteral("OMARCHYTV_MVC_ORIGIN")});
        if (!envOrigin.isEmpty())
            m_mvcOrigin = resolveOrigin(envOrigin);
    }

    m_ocmeClient.loadFromDiskCacheOrFallback();
    m_guidePoller.setChannels(m_ocmeClient.snapshot().channels, m_mvcOrigin);
    m_guidePoller.setActiveChannel(QStringLiteral("mvc-live"));

    connect(&m_ocmeClient, &OcmeDirectoryClient::fetchStateChanged, this, &Backend::ocmeDirectoryChanged);
    connect(&m_ocmeClient, &OcmeDirectoryClient::directoryUpdated, this,
            [this](bool changed, bool /*fromCache*/, bool /*stale*/) {
                m_guidePoller.setChannels(m_ocmeClient.snapshot().channels, m_mvcOrigin);
                if (changed)
                    rebuildChannels();
                emit ocmeDirectoryChanged();
                emit ocmeNetworkStatsChanged();
            });
    connect(&m_guidePoller, &OcmeGuidePoller::channelLiveStateChanged, this, [this](const QString &localId) {
        const OcmeChannelLiveState *st = m_guidePoller.liveState(localId);
        if (!st)
            return;
        QString fallbackArt;
        if (const OcmeChannel *oc = m_ocmeClient.findByLocalId(localId))
            fallbackArt = !oc->branding.posterUrl.isEmpty() ? oc->branding.posterUrl : oc->branding.logoUrl;
        for (ChannelEntry &c : m_channels) {
            if (c.id == localId) {
                c.channelMode = st->channelMode;
                const bool isLiveNow = st->isLive && st->channelMode != QStringLiteral("test") && c.playable;
                c.live = isLiveNow;
                c.badge = isLiveNow ? QStringLiteral("LIVE")
                                    : (c.directoryVisibility == QStringLiteral("coming_soon")
                                           ? QStringLiteral("SOON")
                                           : QStringLiteral("STANDBY"));
                c.liveShowTitle = st->liveShowTitle;
                c.liveTrackTitle = st->liveTrackTitle;
                c.liveProgress = st->liveProgress;
                c.nextSlotTitle = st->nextSlotTitle;
                c.nextSlotTime = st->nextSlotTime;
                if (!st->thumbnailUrl.isEmpty())
                    c.thumbnailUrl = st->thumbnailUrl;
                else if (!fallbackArt.isEmpty())
                    c.thumbnailUrl = fallbackArt;
                c.showrunnerName = st->showrunner.valid ? st->showrunner.name : QString();
                c.showrunnerUrl = st->showrunner.valid ? st->showrunner.url : QString();
                c.showrunnerDomain = st->showrunner.valid ? st->showrunner.domain : QString();
                QVariantList crList;
                crList.reserve(st->creators.size());
                for (const auto &cr : st->creators)
                    crList.append(cr.toVariantMap());
                c.creators = crList;
                c.goLiveActive = st->goLive.active;
                c.goLiveTitle = st->goLive.showTitle;
                c.goLiveHost = st->goLive.hostName;
                break;
            }
        }
        m_channelModel.updateChannelLiveMetadata(localId, *st, fallbackArt);
        const QString curId = currentChannelId();
        if (localId == curId && st->channelMode == QStringLiteral("test") && m_playbackRequested) {
            m_sessionRefreshTimer.stop();
            m_loading = false;
            m_playbackRequested = false;
            m_errorText.clear();
            setActiveStreamUrl(QUrl());
            showToast(tr("%1 is currently on standby").arg(currentTitle()), QStringLiteral("info"));
            emit statusChanged();
        }
        if (localId == curId || (curId.isEmpty() && localId == QStringLiteral("mvc-live")))
            syncActiveChannelGuideFromPoller();
        emit ocmeDirectoryChanged();
    });
    connect(&m_guidePoller, &OcmeGuidePoller::activeScheduleChanged, this, [this](const QString &localId) {
        const QString curId = currentChannelId();
        if (localId == curId || (curId.isEmpty() && localId == QStringLiteral("mvc-live")))
            syncActiveChannelGuideFromPoller();
        emit ocmeDirectoryChanged();
    });
    connect(&m_guidePoller, &OcmeGuidePoller::networkStatsChanged, this, &Backend::ocmeNetworkStatsChanged);
    m_guideTimer.setInterval(45000);
    connect(&m_guideTimer, &QTimer::timeout, this, [this] { refreshBroadcastGuide(false); });
    m_enrollPollTimer.setInterval(2000);
    connect(&m_enrollPollTimer, &QTimer::timeout, this, &Backend::pollEnrollmentStatus);
    m_sessionRefreshTimer.setSingleShot(true);
    connect(&m_sessionRefreshTimer, &QTimer::timeout, this, [this] {
        if (m_playbackRequested && m_currentIndex >= 0 && m_currentIndex < m_channels.size()
            && m_channels.at(m_currentIndex).kind == QStringLiteral("mvc")) {
            bootstrapMvcSession(m_currentIndex, true, /*silentRefresh=*/true);
        }
    });
    m_volumeSaveTimer.setSingleShot(true);
    m_volumeSaveTimer.setInterval(400);
    connect(&m_volumeSaveTimer, &QTimer::timeout, this, [this] { saveConfig(); });
    m_warmKeepAliveTimer.setInterval(12 * 60 * 1000); // Re-warm active neighborhood every 12m
    connect(&m_warmKeepAliveTimer, &QTimer::timeout, this, [this] {
        if (m_playbackRequested && currentIsSmart()) {
            if (const SmartChannel *sc = findSmartChannel(currentChannelId()))
                prefetchNextSmartItem(*sc);
        }
    });
    rebuildChannels();
    for (const QString &url : m_playlistUrls)
        fetchM3uUrl(url);
}

Backend::~Backend() {
    if (m_volumeSaveTimer.isActive()) {
        m_volumeSaveTimer.stop();
        saveConfig();
    }
}

QString Backend::defaultMvcOrigin() {
    return QString::fromLatin1(kDefaultOrigin);
}

QString Backend::resolveOrigin(const QString &overrideOrigin) {
    QString s = overrideOrigin.trimmed();
    while (s.endsWith('/'))
        s.chop(1);
    if (s.isEmpty() || s.contains(' ') || s.contains('\n') || s.contains('\r'))
        return defaultMvcOrigin();
    if (s.startsWith("https://", Qt::CaseInsensitive) && s.size() > 8)
        return s;
    static const QRegularExpression loopback("^http://(127\\.0\\.0\\.1|localhost)(:\\d+)?$",
                                             QRegularExpression::CaseInsensitiveOption);
    if (loopback.match(s).hasMatch())
        return s;
    return defaultMvcOrigin();
}

SessionResult Backend::parseSessionResponse(const QByteArray &jsonBytes) {
    SessionResult out;
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        out.error = QStringLiteral("Invalid session JSON");
        return out;
    }
    const QJsonObject obj = doc.object();
    out.mode = obj.value("mode").toString("hls");
    out.streamUrl = obj.value("streamUrl").toString().trimmed();
    out.webFallbackUrl = obj.value("webFallbackUrl").toString().trimmed();
    out.refreshAfterSec = obj.value("refreshAfter").toInt(0);
    const QJsonObject ch = obj.value("channel").toObject();
    out.channelName = ch.value("name").toString().trimmed();
    if (out.channelName.isEmpty())
        out.channelName = QStringLiteral("The AI Music Video Channel");

    if (out.mode == "webapp") {
        if (!isSafeStreamUrl(out.webFallbackUrl)) {
            out.error = QStringLiteral("Invalid web fallback URL");
            return out;
        }
        out.ok = true;
        return out;
    }
    if (!isSafeStreamUrl(out.streamUrl)) {
        out.error = QStringLiteral("Invalid HLS stream URL");
        return out;
    }
    out.ok = true;
    return out;
}

qint64 Backend::jwtExpiresAtSec(const QString &jwt) {
    const QStringList parts = jwt.split(QLatin1Char('.'));
    if (parts.size() < 2)
        return 0;
    const QByteArray payload = QByteArray::fromBase64(parts.at(1).toLatin1(), QByteArray::Base64UrlEncoding);
    const QJsonObject obj = QJsonDocument::fromJson(payload).object();
    return static_cast<qint64>(obj.value(QStringLiteral("exp")).toDouble(0.0));
}

QVariantMap Backend::parseNowPlayingJson(const QByteArray &jsonBytes) {
    QVariantMap out;
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return out;
    QJsonObject obj = doc.object();
    if (obj.value(QStringLiteral("data")).isObject())
        obj = obj.value(QStringLiteral("data")).toObject();

    const QJsonObject slot = obj.value(QStringLiteral("currentSlot")).toObject();
    const QJsonObject item = obj.value(QStringLiteral("currentItem")).toObject();
    out.insert(QStringLiteral("isLive"), obj.value(QStringLiteral("isLive")).toBool(true));
    out.insert(QStringLiteral("slotId"), slot.value(QStringLiteral("id")).toString());
    out.insert(QStringLiteral("showTitle"), slot.value(QStringLiteral("broadcastTitle")).toString().trimmed());
    out.insert(QStringLiteral("trackTitle"), item.value(QStringLiteral("title")).toString().trimmed());
    out.insert(QStringLiteral("trackCreator"), item.value(QStringLiteral("creatorName")).toString().trimmed());
    double prog = obj.value(QStringLiteral("progress")).toDouble(0.0);
    if (prog > 1.0)
        prog /= 100.0;
    out.insert(QStringLiteral("progress"), qBound(0.0, prog, 1.0));
    return out;
}

QVariantList Backend::parseWeeklyScheduleJson(const QByteArray &jsonBytes, const QString &currentSlotId,
                                              const QString &publicOrigin) {
    return OcmeGuidePoller::parseWeeklySchedulePayload(jsonBytes, currentSlotId, publicOrigin);
}

QUrl Backend::sanitizeExternalEcosystemUrl(const QString &url) {
    const QString safe = OcmeDirectoryClient::normalizeHttpsUrl(url);
    return safe.isEmpty() ? QUrl() : QUrl(safe, QUrl::StrictMode);
}

bool Backend::openExternalEcosystemUrl(const QString &url) {
    const QUrl safe = sanitizeExternalEcosystemUrl(url);
    if (!safe.isValid())
        return false;
    return QDesktopServices::openUrl(safe);
}

void Backend::startBroadcastGuidePolling() {
    m_ocmeClient.fetchAsync(/*includeComingSoon=*/true);
    m_guidePoller.startPolling();
    if (!m_warmKeepAliveTimer.isActive())
        m_warmKeepAliveTimer.start();
    if (!m_featuredWarmScheduled) {
        m_featuredWarmScheduled = true;
        // Start gentle background pre-warming of featured playlists 2.5s after startup
        // so it never competes with initial stream tune-in.
        QTimer::singleShot(2500, this, &Backend::warmFeaturedPlaylists);
    }
}

void Backend::refreshBroadcastGuide(bool forceWeekly) {
    if (!m_mvcEnabled && !forceWeekly)
        return;
    m_guidePoller.refreshActiveChannel(forceWeekly);
}

void Backend::refreshOcmeDirectory(bool includeComingSoon) {
    m_ocmeClient.fetchAsync(includeComingSoon);
}

void Backend::setDiscoveryPanelOpen(bool open) {
    m_guidePoller.setDiscoveryOpen(open);
}

void Backend::syncActiveChannelGuideFromPoller() {
    QString targetId = currentChannelId();
    if (targetId.isEmpty() || !currentIsOcme())
        targetId = QStringLiteral("mvc-live");

    const OcmeChannelLiveState *st = m_guidePoller.liveState(targetId);
    if (st) {
        m_liveOnAir = st->isLive && st->channelMode != QStringLiteral("test");
        m_liveChannelMode = st->channelMode;
        m_liveSlotId = st->slotId;
        m_liveShowTitle = st->liveShowTitle;
        m_liveTrackTitle = st->liveTrackTitle;
        m_liveTrackCreator = st->liveTrackCreator;
        m_liveProgress = st->liveProgress;
        m_liveSlotStartTime = st->slotStartTime;
        m_liveSlotEndTime = st->slotEndTime;
        m_liveNextSlotTitle = st->nextSlotTitle;
        m_liveNextSlotTime = st->nextSlotTime;
        m_liveArtworkUrl = st->thumbnailUrl;
        m_liveShowrunner = st->showrunner.toVariantMap();
        QVariantList crList;
        crList.reserve(st->creators.size());
        for (const auto &cr : st->creators)
            crList.append(cr.toVariantMap());
        m_liveCreators = crList;
        QVariantList progList;
        progList.reserve(st->currentProgram.size());
        for (const auto &pi : st->currentProgram)
            progList.append(pi.toVariantMap());
        m_liveProgramItems = progList;
        m_liveGoLive = st->goLive.toVariantMap();
    } else {
        m_liveOnAir = false;
        m_liveChannelMode.clear();
        m_liveSlotId.clear();
        m_liveShowTitle.clear();
        m_liveTrackTitle.clear();
        m_liveTrackCreator.clear();
        m_liveProgress = 0.0;
        m_liveSlotStartTime.clear();
        m_liveSlotEndTime.clear();
        m_liveNextSlotTitle.clear();
        m_liveNextSlotTime.clear();
        m_liveArtworkUrl.clear();
        m_liveShowrunner.clear();
        m_liveCreators.clear();
        m_liveProgramItems.clear();
        m_liveGoLive.clear();
    }
    if (st && st->channelMode == QStringLiteral("test")) {
        m_scheduleSlots.clear();
        m_liveShowTitle.clear();
    } else {
        m_scheduleSlots = m_guidePoller.scheduleSlotsFor(targetId);
        if (m_liveShowTitle.isEmpty() && !m_scheduleSlots.isEmpty())
            m_liveShowTitle = m_scheduleSlots.first().toMap().value(QStringLiteral("title")).toString();
    }
    emit broadcastGuideChanged();
}

bool Backend::activeChannelHasAttribution() const {
    return !m_liveShowrunner.isEmpty() || !m_liveCreators.isEmpty() || !m_liveProgramItems.isEmpty();
}

QVariantList Backend::ocmeChannels() const {
    QVariantList out;
    for (int i = 0; i < m_channels.size(); ++i) {
        const ChannelEntry &c = m_channels.at(i);
        if (c.kind != QStringLiteral("mvc") && c.kind != QStringLiteral("ocme"))
            continue;
        QVariantMap map = channelDetails(c.id);
        map.insert(QStringLiteral("sourceIndex"), i);
        out.append(map);
    }
    return out;
}

QVariantList Backend::ocmeFeaturedChannels() const {
    QVariantList out;
    for (const OcmeChannel &ch : m_ocmeClient.featuredChannels())
        out.append(channelDetails(ch.canonicalLocalChannelId()));
    return out;
}

QVariantList Backend::ocmeReservations() const {
    QVariantList out;
    for (const OcmeChannelReservation &r : m_ocmeClient.snapshot().reservations) {
        out.append(QVariantMap{
            {QStringLiteral("channelNumber"), r.channelNumber},
            {QStringLiteral("displayNumber"), OcmeDirectoryClient::formatChannelNumber(r.channelNumber)},
            {QStringLiteral("slug"), r.slug},
            {QStringLiteral("label"), r.label},
            {QStringLiteral("reason"), r.reason},
            {QStringLiteral("reservedFor"), r.reservedFor},
            {QStringLiteral("status"), r.status},
        });
    }
    return out;
}

QVariantMap Backend::ocmeNetworkStats() const {
    return m_guidePoller.networkStats();
}

QVariantMap Backend::channelDetails(const QString &channelId) const {
    const QString key = channelId.trimmed();
    const ChannelEntry *entry = nullptr;
    int srcIdx = -1;
    for (int i = 0; i < m_channels.size(); ++i) {
        if (m_channels.at(i).id == key) {
            entry = &m_channels.at(i);
            srcIdx = i;
            break;
        }
    }
    if (!entry)
        return {};
    const OcmeChannel *oc = m_ocmeClient.findByLocalId(entry->id);
    const OcmeChannelLiveState *st = m_guidePoller.liveState(entry->id);

    QVariantMap map{
        {QStringLiteral("id"), entry->id},
        {QStringLiteral("sourceIndex"), srcIdx},
        {QStringLiteral("title"), entry->title},
        {QStringLiteral("shortName"), oc && !oc->shortName.isEmpty() ? oc->shortName : entry->title},
        {QStringLiteral("subtitle"), entry->subtitle},
        {QStringLiteral("tagline"), entry->tagline},
        {QStringLiteral("category"), entry->category},
        {QStringLiteral("badge"), entry->badge},
        {QStringLiteral("kind"), entry->kind},
        {QStringLiteral("live"), entry->live},
        {QStringLiteral("playable"), entry->playable},
        {QStringLiteral("favorite"), entry->favorite},
        {QStringLiteral("channelNumber"), entry->channelNumber},
        {QStringLiteral("displayNumber"), entry->displayNumber},
        {QStringLiteral("slug"), entry->slug},
        {QStringLiteral("accentColor"), entry->accentColor},
        {QStringLiteral("logoUrl"), entry->logoUrl},
        {QStringLiteral("posterUrl"), entry->posterUrl},
        {QStringLiteral("thumbnailUrl"), entry->thumbnailUrl},
        {QStringLiteral("publicOrigin"), entry->publicOrigin},
        {QStringLiteral("domain"), oc ? oc->displayDomain() : QUrl(entry->publicOrigin).host()},
        {QStringLiteral("tvGuideUrl"), entry->tvGuideUrl},
        {QStringLiteral("broadcasterDid"), oc ? oc->broadcasterDid : QString()},
        {QStringLiteral("directoryVisibility"), entry->directoryVisibility},
        {QStringLiteral("featured"), entry->featured},
        {QStringLiteral("featuredRank"), entry->featuredRank},
        {QStringLiteral("featuredBadge"), entry->featuredBadge},
        {QStringLiteral("channelMode"), entry->channelMode},
        {QStringLiteral("liveShowTitle"), entry->liveShowTitle},
        {QStringLiteral("liveTrackTitle"), entry->liveTrackTitle},
        {QStringLiteral("liveProgress"), entry->liveProgress},
        {QStringLiteral("slotStartTime"), st ? st->slotStartTime : QString()},
        {QStringLiteral("slotEndTime"), st ? st->slotEndTime : QString()},
        {QStringLiteral("nextSlotTitle"), entry->nextSlotTitle},
        {QStringLiteral("nextSlotTime"), entry->nextSlotTime},
        {QStringLiteral("showrunnerName"), entry->showrunnerName},
        {QStringLiteral("showrunnerUrl"), entry->showrunnerUrl},
        {QStringLiteral("showrunnerDomain"), entry->showrunnerDomain},
        {QStringLiteral("showrunner"), st ? st->showrunner.toVariantMap() : QVariantMap{}},
        {QStringLiteral("creators"), entry->creators},
        {QStringLiteral("goLiveActive"), entry->goLiveActive},
        {QStringLiteral("goLiveTitle"), entry->goLiveTitle},
        {QStringLiteral("goLiveHost"), entry->goLiveHost},
        {QStringLiteral("goLive"), st ? st->goLive.toVariantMap() : QVariantMap{}},
        {QStringLiteral("originAliases"), oc ? QVariant(oc->branding.originAliases) : QVariant(QStringList{})},
        {QStringLiteral("scheduleSlots"),
         (st && st->channelMode == QStringLiteral("test")) ? QVariantList{}
                                                           : m_guidePoller.scheduleSlotsFor(entry->id)},
    };
    if (st) {
        QVariantList prog;
        prog.reserve(st->currentProgram.size());
        for (const auto &pi : st->currentProgram)
            prog.append(pi.toVariantMap());
        map.insert(QStringLiteral("programItems"), prog);
    }
    return map;
}

void Backend::prefetchChannelSchedule(const QString &channelId) {
    const QString clean = channelId.trimmed();
    if (!clean.isEmpty())
        m_guidePoller.ensureWeeklySchedule(clean, false);
}

bool Backend::tuneOcmeNumber(int channelNumber) {
    if (channelNumber <= 0)
        return false;
    for (int i = 0; i < m_channels.size(); ++i) {
        const ChannelEntry &c = m_channels.at(i);
        if ((c.kind == QStringLiteral("mvc") || c.kind == QStringLiteral("ocme"))
            && c.channelNumber == channelNumber) {
            if (!c.playable || c.channelMode == QStringLiteral("test")) {
                showToast(tr("%1 is currently on standby").arg(c.title), QStringLiteral("info"));
                return false;
            }
            tuneChannel(i, false);
            return true;
        }
    }
    return false;
}

void Backend::fetchNowPlayingFrom(const QString &origin, bool allowPublicFallback) {
    if (m_nowPlayingInFlight)
        return;
    m_nowPlayingInFlight = true;
    QNetworkRequest req{QUrl(origin + QString::fromLatin1(kNowPlayingPath))};
    req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUserAgent));
    req.setRawHeader("Accept", "application/json");
    req.setTransferTimeout(6000);
    QNetworkReply *reply = m_network.get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, allowPublicFallback] {
        reply->deleteLater();
        m_nowPlayingInFlight = false;
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (reply->error() != QNetworkReply::NoError || code < 200 || code >= 300) {
            if (allowPublicFallback)
                fetchNowPlayingFrom(defaultMvcOrigin(), false);
            return;
        }
        const QVariantMap np = parseNowPlayingJson(reply->readAll());
        if (np.isEmpty())
            return;
        const QString prevSlotId = m_liveSlotId;
        m_liveOnAir = np.value(QStringLiteral("isLive"), true).toBool();
        m_liveSlotId = np.value(QStringLiteral("slotId")).toString();
        m_liveShowTitle = np.value(QStringLiteral("showTitle")).toString();
        m_liveTrackTitle = np.value(QStringLiteral("trackTitle")).toString();
        m_liveTrackCreator = np.value(QStringLiteral("trackCreator")).toString();
        m_liveProgress = np.value(QStringLiteral("progress"), 0.0).toDouble();
        if (m_liveSlotId != prevSlotId && !m_rawWeeklyScheduleJson.isEmpty()) {
            const QVariantList updated = parseWeeklyScheduleJson(m_rawWeeklyScheduleJson, m_liveSlotId);
            if (!updated.isEmpty())
                m_scheduleSlots = updated;
        }
        emit broadcastGuideChanged();
    });
}

void Backend::fetchWeeklyScheduleFrom(const QString &origin, bool allowPublicFallback) {
    if (m_weeklyScheduleInFlight)
        return;
    m_weeklyScheduleInFlight = true;
    QNetworkRequest req{QUrl(origin + QString::fromLatin1(kWeeklySchedulePath))};
    req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUserAgent));
    req.setRawHeader("Accept", "application/json");
    req.setTransferTimeout(6000);
    QNetworkReply *reply = m_network.get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, allowPublicFallback] {
        reply->deleteLater();
        m_weeklyScheduleInFlight = false;
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (reply->error() != QNetworkReply::NoError || code < 200 || code >= 300) {
            if (allowPublicFallback)
                fetchWeeklyScheduleFrom(defaultMvcOrigin(), false);
            return;
        }
        const QByteArray raw = reply->readAll();
        const QVariantList parsedSlots = parseWeeklyScheduleJson(raw, m_liveSlotId);
        if (!parsedSlots.isEmpty()) {
            m_rawWeeklyScheduleJson = raw;
            m_hasFetchedWeekly = true;
            m_lastWeeklyFetchTimer.restart();
            m_scheduleSlots = parsedSlots;
            if (m_liveShowTitle.isEmpty())
                m_liveShowTitle = parsedSlots.first().toMap().value(QStringLiteral("title")).toString();
            emit broadcastGuideChanged();
        }
    });
}

QList<ChannelEntry> Backend::parseM3u(const QString &m3uText) {
    QList<ChannelEntry> out;
    const QStringList lines = m3uText.split(QRegularExpression("\\r?\\n"));
    QString pendingTitle;
    QString pendingGroup;
    QString pendingLogo;
    static const QRegularExpression groupRe("group-title=\"([^\"]*)\"");
    static const QRegularExpression tvgNameRe("tvg-name=\"([^\"]*)\"");
    static const QRegularExpression tvgLogoRe("tvg-logo=\"([^\"]*)\"");

    for (const QString &raw : lines) {
        if (out.size() >= 2000)
            break;
        const QString line = raw.trimmed();
        if (line.isEmpty())
            continue;
        if (line.startsWith("#EXTINF")) {
            const qsizetype comma = line.indexOf(',');
            const QString attrs = comma >= 0 ? line.left(comma) : line;
            const QString after = comma >= 0 ? line.mid(comma + 1).trimmed() : QString();
            const QRegularExpressionMatch gm = groupRe.match(attrs);
            const QRegularExpressionMatch tm = tvgNameRe.match(attrs);
            const QRegularExpressionMatch lm = tvgLogoRe.match(attrs);
            pendingGroup = gm.hasMatch() ? gm.captured(1).trimmed() : QStringLiteral("IPTV");
            pendingTitle = !after.isEmpty() ? after : (tm.hasMatch() ? tm.captured(1).trimmed() : QString());
            pendingLogo = lm.hasMatch() ? lm.captured(1).trimmed() : QString();
        } else if (!line.startsWith('#')) {
            if (line.startsWith("https://", Qt::CaseInsensitive) || line.startsWith("http://", Qt::CaseInsensitive)) {
                ChannelEntry entry;
                const QByteArray urlHash =
                    QCryptographicHash::hash(line.toUtf8(), QCryptographicHash::Sha256).toHex().left(12);
                entry.id = QStringLiteral("m3u-") + QString::fromLatin1(urlHash);
                entry.title = pendingTitle.isEmpty() ? line : pendingTitle;
                entry.subtitle = QUrl(line).host();
                entry.category = pendingGroup.isEmpty() ? QStringLiteral("IPTV") : pendingGroup;
                entry.badge = QStringLiteral("M3U");
                entry.logoUrl = PlaylistCodec::isSafeExternalUrl(pendingLogo, false) ? pendingLogo : QString();
                entry.url = line;
                entry.kind = QStringLiteral("m3u");
                entry.live = true;
                out.append(entry);
            }
            pendingTitle.clear();
            pendingGroup.clear();
            pendingLogo.clear();
        }
    }
    return out;
}

QVariantList Backend::channels() const {
    QVariantList list;
    list.reserve(m_channels.size());
    for (const ChannelEntry &c : m_channels) {
        QVariantMap map;
        map.insert("id", c.id);
        map.insert("title", c.title);
        map.insert("subtitle", c.subtitle);
        map.insert("category", c.category);
        map.insert("badge", c.badge);
        map.insert("logoUrl", c.logoUrl);
        map.insert("url", c.url);
        map.insert("kind", c.kind);
        map.insert("live", c.live);
        map.insert("favorite", c.favorite);
        map.insert("channelNumber", c.channelNumber);
        map.insert("displayNumber", c.displayNumber);
        map.insert("directoryVisibility", c.directoryVisibility);
        map.insert("playable", c.playable);
        map.insert("publicOrigin", c.publicOrigin);
        map.insert("tvGuideUrl", c.tvGuideUrl);
        map.insert("channelMode", c.channelMode);
        map.insert("liveShowTitle", c.liveShowTitle);
        map.insert("nextSlotTitle", c.nextSlotTitle);
        map.insert("nextSlotTime", c.nextSlotTime);
        map.insert("showrunnerName", c.showrunnerName);
        map.insert("showrunnerUrl", c.showrunnerUrl);
        map.insert("showrunnerDomain", c.showrunnerDomain);
        map.insert("creators", c.creators);
        map.insert("goLiveActive", c.goLiveActive);
        list.append(map);
    }
    return list;
}

QString Backend::currentChannelId() const {
    return (m_currentIndex >= 0 && m_currentIndex < m_channels.size()) ? m_channels.at(m_currentIndex).id : QString();
}

QString Backend::currentTitle() const {
    if (m_currentIndex >= 0 && m_currentIndex < m_channels.size())
        return m_channels.at(m_currentIndex).title;
    return m_adHocTitle;
}

QString Backend::currentSubtitle() const {
    if (m_currentIndex >= 0 && m_currentIndex < m_channels.size())
        return m_channels.at(m_currentIndex).subtitle;
    return m_adHocSubtitle;
}

QString Backend::currentCategory() const {
    if (m_currentIndex >= 0 && m_currentIndex < m_channels.size())
        return m_channels.at(m_currentIndex).category;
    return m_adHocTitle.isEmpty() ? QString() : QStringLiteral("Bezz Pick");
}

QString Backend::currentBadge() const {
    if (m_currentIndex >= 0 && m_currentIndex < m_channels.size())
        return m_channels.at(m_currentIndex).badge;
    return m_adHocTitle.isEmpty() ? QString() : QStringLiteral("BEZZ");
}

QString Backend::currentDisplayNumber() const {
    if (m_currentIndex >= 0 && m_currentIndex < m_channels.size())
        return m_channels.at(m_currentIndex).displayNumber;
    return QString();
}

QString Backend::currentDomain() const {
    if (m_currentIndex >= 0 && m_currentIndex < m_channels.size()) {
        const ChannelEntry &c = m_channels.at(m_currentIndex);
        if (!c.publicOrigin.isEmpty()) {
            QString h = QUrl(c.publicOrigin).host().toLower();
            if (h.startsWith(QStringLiteral("www.")))
                h = h.mid(4);
            return h;
        }
    }
    return QString();
}

QString Backend::currentPublicOrigin() const {
    if (m_currentIndex >= 0 && m_currentIndex < m_channels.size())
        return m_channels.at(m_currentIndex).publicOrigin;
    return QString();
}

QString Backend::currentTvGuideUrl() const {
    if (m_currentIndex >= 0 && m_currentIndex < m_channels.size())
        return m_channels.at(m_currentIndex).tvGuideUrl;
    return QString();
}

bool Backend::currentIsOcme() const {
    if (m_currentIndex < 0 || m_currentIndex >= m_channels.size())
        return false;
    const QString k = m_channels.at(m_currentIndex).kind;
    return k == QStringLiteral("mvc") || k == QStringLiteral("ocme");
}

bool Backend::currentLive() const {
    return (m_currentIndex >= 0 && m_currentIndex < m_channels.size()) ? m_channels.at(m_currentIndex).live : false;
}

bool Backend::currentFavorite() const {
    const QString id = currentChannelId();
    return !id.isEmpty() && m_favorites.contains(id);
}

bool Backend::currentIsSmart() const {
    return (m_currentIndex >= 0 && m_currentIndex < m_channels.size())
           && m_channels.at(m_currentIndex).kind == QStringLiteral("smart");
}

QString Backend::currentSmartTrackTitle() const {
    const QString id = currentChannelId();
    for (const SmartChannel &sc : m_smartChannels) {
        if (sc.id == id && !sc.items.isEmpty()) {
            const int idx = qBound(0, sc.cursor, static_cast<int>(sc.items.size()) - 1);
            return sc.items.at(idx).title;
        }
    }
    return QString();
}

QString Backend::currentSmartTrackPosition() const {
    const QString id = currentChannelId();
    for (const SmartChannel &sc : m_smartChannels) {
        if (sc.id == id && !sc.items.isEmpty()) {
            const int idx = qBound(0, sc.cursor, static_cast<int>(sc.items.size()) - 1);
            return QStringLiteral("%1/%2").arg(idx + 1).arg(sc.items.size());
        }
    }
    return QString();
}

QVariantList Backend::currentSmartTracks() const {
    QVariantList out;
    const QString id = currentChannelId();
    for (const SmartChannel &sc : m_smartChannels) {
        if (sc.id != id)
            continue;
        const int limit = qMin<int>(sc.items.size(), 200);
        out.reserve(limit);
        for (int i = 0; i < limit; ++i) {
            const MediaItem &it = sc.items.at(i);
            out.append(QVariantMap{
                {QStringLiteral("id"), it.id},
                {QStringLiteral("title"), it.title},
                {QStringLiteral("creator"), it.creator},
                {QStringLiteral("durationSec"), it.durationSec},
                {QStringLiteral("connector"), it.connector},
            });
        }
        break;
    }
    return out;
}

int Backend::currentSmartTrackIndex() const {
    const QString id = currentChannelId();
    for (const SmartChannel &sc : m_smartChannels) {
        if (sc.id == id && !sc.items.isEmpty())
            return qBound(0, sc.cursor, static_cast<int>(sc.items.size()) - 1);
    }
    return -1;
}

QString Backend::currentArtworkUrl() const {
    const QString id = currentChannelId();
    for (const SmartChannel &sc : m_smartChannels) {
        if (sc.id == id && !sc.items.isEmpty()) {
            const int idx = qBound(0, sc.cursor, static_cast<int>(sc.items.size()) - 1);
            if (!sc.items.at(idx).thumbnailUrl.isEmpty())
                return sc.items.at(idx).thumbnailUrl;
        }
    }
    if (m_currentIndex >= 0 && m_currentIndex < m_channels.size())
        return m_channels.at(m_currentIndex).logoUrl;
    return QString();
}

QString Backend::editorTitle() const {
    const SmartChannel *sc = findSmartChannel(m_editorChannelId);
    return sc ? sc->title : QString();
}

QString Backend::editorFolder() const {
    const SmartChannel *sc = findSmartChannel(m_editorChannelId);
    return sc ? sc->folder : QString();
}

QString Backend::editorPlayMode() const {
    const SmartChannel *sc = findSmartChannel(m_editorChannelId);
    return sc ? sc->playMode : QStringLiteral("sequential");
}

QString Backend::editorDescription() const {
    const SmartChannel *sc = findSmartChannel(m_editorChannelId);
    return sc ? sc->description : QString();
}

QString Backend::editorGenre() const {
    const SmartChannel *sc = findSmartChannel(m_editorChannelId);
    return sc ? sc->genre : QString();
}

QString Backend::editorMood() const {
    const SmartChannel *sc = findSmartChannel(m_editorChannelId);
    return sc ? sc->mood : QString();
}

QString Backend::editorTagsCsv() const {
    const SmartChannel *sc = findSmartChannel(m_editorChannelId);
    return sc ? sc->tags.join(QStringLiteral(", ")) : QString();
}

QString Backend::editorCuratorNote() const {
    const SmartChannel *sc = findSmartChannel(m_editorChannelId);
    return sc ? sc->curatorNote : QString();
}

void Backend::setPlaying(bool playing) {
    if (m_playing == playing)
        return;
    m_playing = playing;
    if (playing) {
        m_smartRetryCount = 0;
        m_smartConsecutiveSkips = 0;
    }
    emit playbackStateChanged();
}

void Backend::setBuffering(bool buffering) {
    if (m_buffering == buffering)
        return;
    m_buffering = buffering;
    emit playbackStateChanged();
}

void Backend::setMainVideoReady(bool ready) {
    if (m_mainVideoReady == ready)
        return;
    m_mainVideoReady = ready;
    if (ready) {
        m_mvcRetryCount = 0;
        m_smartRetryCount = 0;
        m_smartConsecutiveSkips = 0;
    }
    emit playbackStateChanged();
}

void Backend::setPlaybackRate(double rate) {
    const double clamped = qRound(qBound(0.5, rate, 2.0) * 100.0) / 100.0;
    if (qFuzzyCompare(m_playbackRate + 1.0, clamped + 1.0))
        return;
    m_playbackRate = clamped;
    emit playbackRateChanged();
}

void Backend::cyclePlaybackRate() {
    static const double kRates[] = {1.0, 1.25, 1.5, 2.0, 0.75};
    int nextIdx = 0;
    for (int i = 0; i < 5; ++i) {
        if (qAbs(m_playbackRate - kRates[i]) < 0.05) {
            nextIdx = (i + 1) % 5;
            break;
        }
    }
    setPlaybackRate(kRates[nextIdx]);
    showToast(tr("Playback speed: %1×").arg(QString::number(m_playbackRate, 'g', 3)));
}

void Backend::stepPlaybackRate(int delta) {
    static const double kRates[] = {0.5, 0.75, 1.0, 1.25, 1.5, 1.75, 2.0};
    int cur = 2;
    for (int i = 0; i < 7; ++i) {
        if (qAbs(m_playbackRate - kRates[i]) < 0.05) {
            cur = i;
            break;
        }
    }
    const int next = qBound(0, cur + delta, 6);
    setPlaybackRate(kRates[next]);
    showToast(tr("Playback speed: %1×").arg(QString::number(m_playbackRate, 'g', 3)));
}

void Backend::updateMediaTimeline(qint64 positionMs, qint64 durationMs, bool seekable, bool wasSeeked) {
    const qint64 clampedPos = qMax<qint64>(0, positionMs);
    const qint64 clampedDur = qMax<qint64>(0, durationMs);
    const bool metaChanged = (m_mediaDurationMs != clampedDur) || (m_mediaSeekable != seekable);
    const bool posChanged = (qAbs(m_mediaPositionMs - clampedPos) >= 250) || wasSeeked;
    m_mediaPositionMs = clampedPos;
    m_mediaDurationMs = clampedDur;
    m_mediaSeekable = seekable;
    if (metaChanged || posChanged)
        emit timelineChanged();
    emit positionSynced(m_mediaPositionMs, wasSeeked);
}

void Backend::setMusicVideoChannelEnabled(bool enabled) {
    if (m_mvcEnabled == enabled)
        return;
    m_mvcEnabled = enabled;
    saveConfig();
    rebuildChannels();
    emit settingsChanged();
}

void Backend::setMvcOrigin(const QString &origin) {
    const QString cleaned = origin.trimmed().isEmpty() ? QString() : resolveOrigin(origin);
    if (m_mvcOrigin == cleaned)
        return;
    m_mvcOrigin = cleaned;
    saveConfig();
    emit settingsChanged();
    showToast(cleaned.isEmpty() ? tr("Using default channel server") : tr("Server override saved"));
}

void Backend::setAimvcBrandTheme(bool enabled) {
    if (m_aimvcBrandTheme == enabled)
        return;
    m_aimvcBrandTheme = enabled;
    saveConfig();
    emit settingsChanged();
    showToast(enabled ? tr("Using active skin palette") : tr("Following Omarchy desktop theme"));
}

void Backend::setActiveSkinId(const QString &skinId) {
    const QString clean = skinId.trimmed().toLower();
    if (clean.isEmpty() || m_activeSkinId == clean)
        return;
    m_activeSkinId = clean;
    saveConfig();
    emit settingsChanged();
}

void Backend::setPrerollSkinDir(const QString &dirPath) {
    m_preroll.setSkinPrerollDir(dirPath);
    emit prerollChanged();
}

void Backend::setAutoTuneOnLaunch(bool enabled) {
    if (m_autoTuneOnLaunch == enabled)
        return;
    m_autoTuneOnLaunch = enabled;
    saveConfig();
    emit settingsChanged();
}

void Backend::setUiZoom(double zoom) {
    const double clamped = qRound(qBound(0.80, zoom, 1.45) * 20.0) / 20.0;
    if (qFuzzyCompare(m_uiZoom + 1.0, clamped + 1.0))
        return;
    m_uiZoom = clamped;
    saveConfig();
    emit settingsChanged();
}

void Backend::zoomIn() {
    setUiZoom(m_uiZoom + 0.10);
    showToast(tr("Interface scale: %1%").arg(qRound(m_uiZoom * 100)));
}

void Backend::zoomOut() {
    setUiZoom(m_uiZoom - 0.10);
    showToast(tr("Interface scale: %1%").arg(qRound(m_uiZoom * 100)));
}

void Backend::resetZoom() {
    setUiZoom(1.0);
    showToast(tr("Interface scale reset (100%)"));
}

void Backend::setAmbientMode(bool enabled) {
    if (m_ambientMode == enabled)
        return;
    m_ambientMode = enabled;
    saveConfig();
    emit settingsChanged();
    showToast(enabled ? tr("Ambient glow on") : tr("Ambient glow off"));
}

void Backend::setFillScreen(bool enabled) {
    setAspectMode(enabled ? 1 : 0);
}

void Backend::setAspectMode(int mode) {
    const int clamped = qBound(0, mode, 2);
    const bool nextFill = (clamped == 1);
    if (m_aspectMode == clamped && m_fillScreen == nextFill)
        return;
    m_aspectMode = clamped;
    m_fillScreen = nextFill;
    saveConfig();
    emit settingsChanged();
    if (clamped == 0)
        showToast(tr("Video: Ambient Cinema Fit"));
    else if (clamped == 1)
        showToast(tr("Video: Full-bleed Cinema Fill"));
    else
        showToast(tr("Video: Studio Matte Fit"));
}

void Backend::cycleAspectMode() {
    setAspectMode((m_aspectMode + 1) % 3);
}

void Backend::setAutoHideHud(bool enabled) {
    if (m_autoHideHud == enabled)
        return;
    m_autoHideHud = enabled;
    saveConfig();
    emit settingsChanged();
}

void Backend::setWheelVolumeEnabled(bool enabled) {
    if (m_wheelVolumeEnabled == enabled)
        return;
    m_wheelVolumeEnabled = enabled;
    saveConfig();
    emit settingsChanged();
    showToast(enabled ? tr("Scroll over video adjusts player volume")
                      : tr("Scroll-to-volume disabled — use fader or system volume"));
}

void Backend::setVolume(double volume) {
    const double clamped = qRound(qBound(0.0, volume, 1.0) * 100.0) / 100.0;
    if (qFuzzyCompare(m_volume + 1.0, clamped + 1.0))
        return;
    m_volume = clamped;
    m_volumeSaveTimer.start();
    emit audioChanged();
}

void Backend::setMuted(bool muted) {
    if (m_muted == muted)
        return;
    m_muted = muted;
    emit audioChanged();
}

void Backend::adjustVolume(double delta) {
    if (m_muted && delta > 0.0)
        setMuted(false);
    setVolume(m_volume + delta);
}

void Backend::resetVolumeUnity() {
    if (m_muted)
        setMuted(false);
    setVolume(1.0);
    showToast(tr("Player volume: 100% (matches system volume)"));
}

bool Backend::seedDefaultSmartChannelsIfMissing() {
    const QString userPath = m_configDir + QStringLiteral("/smart-channels.json");
    if (QFileInfo::exists(userPath) || !m_smartChannels.isEmpty())
        return false;
    QFile bundled(QStringLiteral(":/defaults/smart-channels.json"));
    if (!bundled.open(QIODevice::ReadOnly))
        return false;
    const QJsonArray arr = QJsonDocument::fromJson(bundled.readAll()).array();
    if (arr.isEmpty())
        return false;
    QSet<QString> seenIds;
    for (const QJsonValue &v : arr) {
        SmartChannel sc = SmartChannel::fromJson(v.toObject());
        if (!sc.id.isEmpty() && !sc.title.isEmpty() && !seenIds.contains(sc.id)) {
            seenIds.insert(sc.id);
            if (sc.subtitle.isEmpty())
                refreshSmartChannelSubtitle(sc);
            m_smartChannels.append(sc);
        }
    }
    if (m_smartChannels.isEmpty())
        return false;
    saveSmartChannels();
    rebuildChannels();
    return true;
}

int Backend::restoreDefaultSmartChannels() {
    QFile bundled(QStringLiteral(":/defaults/smart-channels.json"));
    if (!bundled.open(QIODevice::ReadOnly))
        return 0;
    const QJsonArray arr = QJsonDocument::fromJson(bundled.readAll()).array();
    int added = 0;
    for (const QJsonValue &v : arr) {
        SmartChannel sc = SmartChannel::fromJson(v.toObject());
        if (sc.id.isEmpty() || sc.title.isEmpty())
            continue;
        if (findSmartChannel(sc.id) != nullptr)
            continue;
        if (sc.subtitle.isEmpty())
            refreshSmartChannelSubtitle(sc);
        m_smartChannels.append(sc);
        ++added;
    }
    if (added > 0) {
        saveSmartChannels();
        rebuildChannels();
        showToast(tr("Restored %Ln default playlists", "", added), QStringLiteral("success"));
    } else {
        showToast(tr("All default playlists are already in your library"));
    }
    return added;
}

int Backend::localStudioChannelCount() const {
    int n = 0;
    for (const SmartChannel &sc : m_smartChannels) {
        if (sc.id.startsWith(QStringLiteral("smart-local-"))
            || (sc.connectors.size() == 1 && sc.connectors.first() == QStringLiteral("local"))) {
            ++n;
        }
    }
    return n;
}

int Backend::syncLocalStudioPlaylists(bool silent) {
    if (!m_connectors.localMediaEnabled()) {
        if (silent)
            return 0;
        m_connectors.setLocalMediaEnabled(true);
        saveConfig();
        emit settingsChanged();
    }
    return syncLocalStudioPlaylistsFromRoots(ConnectorManager::approvedLocalMediaRoots(m_connectors.localMediaDir()),
                                             silent);
}

int Backend::syncLocalStudioPlaylistsFromRoots(const QStringList &roots, bool silent) {
    const QList<LocalStudioMedia> discovered = ConnectorManager::scanLocalStudioLibrary(roots);

    struct BucketSpec {
        QString id;
        QString title;
        QString folder;
        QString genre;
        QString mood;
        QString description;
        QStringList tags;
        QList<MediaItem> items;
        QSet<QString> seenKeys;
    };

    QList<BucketSpec> buckets = {
        {QStringLiteral("smart-local-djsquircle-all"),
         QStringLiteral("DJ Squircle Studio · Local Masters"),
         QStringLiteral("Local Studio"),
         QStringLiteral("Local Studio"),
         QStringLiteral("Creator Vault"),
         QStringLiteral("All finished local-engine studio masters discovered on this Omarchy workstation."),
         {QStringLiteral("local"), QStringLiteral("studio"), QStringLiteral("djsquircle"), QStringLiteral("omarchy")},
         {},
         {}},
        {QStringLiteral("smart-local-solunaria-archive"),
         QStringLiteral("Solunaria & Deep Archive"),
         QStringLiteral("Local Studio"),
         QStringLiteral("Sci-Fi & Lore"),
         QStringLiteral("Mythic"),
         QStringLiteral("Local Solunaria, Stone Archive, and Wave origin masters."),
         {QStringLiteral("local"), QStringLiteral("solunaria"), QStringLiteral("archive"), QStringLiteral("omarchy")},
         {},
         {}},
        {QStringLiteral("smart-local-action-sports"),
         QStringLiteral("Action Sports · Local Vault"),
         QStringLiteral("Local Studio"),
         QStringLiteral("Action Sports"),
         QStringLiteral("High Energy"),
         QStringLiteral("Finished local action sports and adrenaline studio cuts."),
         {QStringLiteral("local"), QStringLiteral("action-sports"), QStringLiteral("omarchy")},
         {},
         {}},
        {QStringLiteral("smart-local-ocme-trilogy"),
         QStringLiteral("OCME v2 Trilogy"),
         QStringLiteral("Local Studio"),
         QStringLiteral("Creator Economy"),
         QStringLiteral("Visionary"),
         QStringLiteral("Creator, Showrunner, and Broadcaster Cubi v2 studio films."),
         {QStringLiteral("local"), QStringLiteral("ocme"), QStringLiteral("trilogy"), QStringLiteral("omarchy")},
         {},
         {}},
        {QStringLiteral("smart-local-videos"),
         QStringLiteral("Local Videos"),
         QStringLiteral("Local Library"),
         QStringLiteral("Local Library"),
         QStringLiteral("Personal"),
         QStringLiteral("Finished videos discovered in your local Videos library."),
         {QStringLiteral("local"), QStringLiteral("videos")},
         {},
         {}},
    };

    auto addToBucket = [&buckets](int idx, const MediaItem &item) {
        const QString key = item.canonicalKey();
        if (key.isEmpty() || buckets[idx].seenKeys.contains(key))
            return;
        buckets[idx].seenKeys.insert(key);
        buckets[idx].items.append(item);
    };

    for (const LocalStudioMedia &m : discovered) {
        const QString hay = (m.filePath + QLatin1Char(' ') + m.setSlug + QLatin1Char(' ') + m.item.title
                             + QLatin1Char(' ') + m.item.creator + QLatin1Char(' ') + m.series + QLatin1Char(' ')
                             + m.wave + QLatin1Char(' ') + m.styleTheme + QLatin1Char(' ') + m.collectionTag)
                                .toLower();

        const bool isDjSquircle = m.isStudioSet || hay.contains(QStringLiteral("djsquircle"))
                                  || hay.contains(QStringLiteral("dj squircle"));
        const bool isSolunaria = hay.contains(QStringLiteral("solunaria"))
                                 || hay.contains(QStringLiteral("library-100"))
                                 || hay.contains(QStringLiteral("ocme-100"))
                                 || hay.contains(QStringLiteral("eridug"))
                                 || hay.contains(QStringLiteral("signal-and-the-stone"))
                                 || hay.contains(QStringLiteral("stone-archive"))
                                 || hay.contains(QStringLiteral("stone archive"))
                                 || hay.contains(QStringLiteral("mul.apin"))
                                 || hay.contains(QStringLiteral("deep-archive"))
                                 || hay.contains(QStringLiteral("deep archive"))
                                 || !m.wave.isEmpty();
        const bool isActionSports = hay.contains(QStringLiteral("action-sport"))
                                    || hay.contains(QStringLiteral("action_sport"))
                                    || hay.contains(QStringLiteral("action sport"))
                                    || hay.contains(QStringLiteral("actionsport"))
                                    || hay.contains(QStringLiteral("skate"))
                                    || hay.contains(QStringLiteral("snowboard"))
                                    || hay.contains(QStringLiteral("surf"))
                                    || hay.contains(QStringLiteral("bmx"))
                                    || hay.contains(QStringLiteral("parkour"))
                                    || hay.contains(QStringLiteral("motocross"))
                                    || hay.contains(QStringLiteral("mtb"))
                                    || hay.contains(QStringLiteral("freeride"))
                                    || hay.contains(QStringLiteral("wingsuit"))
                                    || hay.contains(QStringLiteral("drift"))
                                    || hay.contains(QStringLiteral("rally"));
        const bool isOcmeTrilogy = hay.contains(QStringLiteral("ocme-v2"))
                                   || hay.contains(QStringLiteral("ocme_v2"))
                                   || hay.contains(QStringLiteral("ocme-trilogy"))
                                   || hay.contains(QStringLiteral("ocme_trilogy"))
                                   || hay.contains(QStringLiteral("creator-cubi"))
                                   || hay.contains(QStringLiteral("showrunner-cubi"))
                                   || hay.contains(QStringLiteral("broadcaster-cubi"))
                                   || hay.contains(QStringLiteral("creator cubi"))
                                   || hay.contains(QStringLiteral("showrunner cubi"))
                                   || hay.contains(QStringLiteral("broadcaster cubi"));
        const bool isVideosRoot =
            QFileInfo(m.rootPath).fileName().compare(QStringLiteral("videos"), Qt::CaseInsensitive) == 0
            || m.filePath.toLower().contains(QStringLiteral("/videos/"));

        if (isDjSquircle)
            addToBucket(0, m.item);
        if (isSolunaria)
            addToBucket(1, m.item);
        if (isActionSports)
            addToBucket(2, m.item);
        if (isOcmeTrilogy)
            addToBucket(3, m.item);
        if (isVideosRoot || !isDjSquircle)
            addToBucket(4, m.item);
    }

    auto itemsEqual = [](const QList<MediaItem> &a, const QList<MediaItem> &b) {
        if (a.size() != b.size())
            return false;
        for (int i = 0; i < a.size(); ++i) {
            if (a[i].id != b[i].id || a[i].title != b[i].title || a[i].creator != b[i].creator
                || a[i].durationSec != b[i].durationSec || a[i].thumbnailUrl != b[i].thumbnailUrl
                || a[i].sourceUri != b[i].sourceUri || a[i].playableUrl != b[i].playableUrl) {
                return false;
            }
        }
        return true;
    };

    QSet<QString> managedIds;
    QSet<QString> activeManagedIds;
    for (const BucketSpec &b : buckets) {
        managedIds.insert(b.id);
        if (!b.items.isEmpty())
            activeManagedIds.insert(b.id);
    }

    bool changed = false;

    // Remove managed auto-playlists that no longer have any discovered videos (never touch user/default channels).
    for (int i = m_smartChannels.size() - 1; i >= 0; --i) {
        const QString &id = m_smartChannels.at(i).id;
        if (managedIds.contains(id) && !activeManagedIds.contains(id)) {
            if (m_editorChannelId == id)
                closePlaylistEditor();
            m_smartChannels.removeAt(i);
            changed = true;
        }
    }

    const QString nowIso = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    int syncedPlaylists = 0;
    for (const BucketSpec &b : buckets) {
        if (b.items.isEmpty())
            continue;
        ++syncedPlaylists;

        SmartChannel *existing = findSmartChannelMut(b.id);
        if (existing) {
            const bool metaDiff = existing->title != b.title || existing->folder != b.folder
                                  || existing->genre != b.genre || existing->mood != b.mood
                                  || existing->description != b.description || existing->tags != b.tags
                                  || existing->connectors != QStringList{QStringLiteral("local")};
            const bool listDiff = !itemsEqual(existing->items, b.items);
            if (metaDiff || listDiff) {
                existing->title = b.title;
                existing->folder = b.folder;
                existing->genre = b.genre;
                existing->mood = b.mood;
                existing->description = b.description;
                existing->tags = b.tags;
                existing->connectors = {QStringLiteral("local")};
                existing->items = b.items;
                existing->cursor = qBound(0, existing->cursor, static_cast<int>(existing->items.size()) - 1);
                existing->updatedAt = nowIso;
                refreshSmartChannelSubtitle(*existing);
                changed = true;
                if (m_editorChannelId == existing->id) {
                    m_editorModel.setItems(existing->items);
                    emit editorChanged();
                }
            }
        } else {
            SmartChannel sc;
            sc.id = b.id;
            sc.title = b.title;
            sc.folder = b.folder;
            sc.genre = b.genre;
            sc.mood = b.mood;
            sc.description = b.description;
            sc.tags = b.tags;
            sc.playMode = QStringLiteral("sequential");
            sc.connectors = {QStringLiteral("local")};
            sc.items = b.items;
            sc.cursor = 0;
            sc.updatedAt = nowIso;
            refreshSmartChannelSubtitle(sc);
            m_smartChannels.append(sc);
            changed = true;
        }
    }

    if (changed) {
        saveSmartChannels();
        rebuildChannels();
        emit smartTrackChanged();
    }

    if (!silent) {
        if (syncedPlaylists > 0) {
            showToast(tr("Synced %1 local studio playlists (%2 videos)")
                          .arg(syncedPlaylists)
                          .arg(discovered.size()),
                      QStringLiteral("success"));
        } else {
            showToast(tr("No finished local studio videos found"));
        }
    }
    return syncedPlaylists;
}

const SmartChannel *Backend::findSmartChannel(const QString &channelId) const {
    for (const SmartChannel &sc : m_smartChannels) {
        if (sc.id == channelId)
            return &sc;
    }
    return nullptr;
}

SmartChannel *Backend::findSmartChannelMut(const QString &channelId) {
    for (SmartChannel &sc : m_smartChannels) {
        if (sc.id == channelId)
            return &sc;
    }
    return nullptr;
}

void Backend::pushUndoSnapshot(const QString &label) {
    m_undoStack.append(UndoSnapshot{label, m_smartChannels});
    while (m_undoStack.size() > kMaxUndoDepth)
        m_undoStack.removeFirst();
    emit undoChanged();
}

void Backend::refreshSmartChannelSubtitle(SmartChannel &sc) const {
    QStringList parts;
    if (!sc.folder.isEmpty())
        parts << sc.folder;
    parts << tr("%Ln items", "", static_cast<int>(sc.items.size()));
    const int dur = sc.totalDurationSec();
    if (dur > 0)
        parts << PlaylistCodec::formatTotalDuration(dur);
    if (sc.playMode == QStringLiteral("shuffle"))
        parts << tr("Shuffle");
    else if (sc.playMode == QStringLiteral("loop"))
        parts << tr("Loop");
    sc.subtitle = parts.join(QStringLiteral(" · "));
}

QString Backend::saveSmartChannel(SmartChannel channel) {
    if (channel.id.trimmed().isEmpty()) {
        const QString baseId = slugifyId(channel.title);
        QString candidate = baseId;
        int suffix = 2;
        while (findSmartChannel(candidate) != nullptr)
            candidate = QStringLiteral("%1-%2").arg(baseId).arg(suffix++);
        channel.id = candidate;
    }
    if (channel.updatedAt.isEmpty())
        channel.updatedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    refreshSmartChannelSubtitle(channel);

    bool replaced = false;
    for (int i = 0; i < m_smartChannels.size(); ++i) {
        if (m_smartChannels[i].id == channel.id) {
            m_smartChannels[i] = channel;
            replaced = true;
            break;
        }
    }
    if (!replaced)
        m_smartChannels.prepend(channel);

    saveSmartChannels();
    rebuildChannels();
    if (m_editorChannelId == channel.id) {
        m_editorModel.setItems(channel.items);
        emit editorChanged();
    }
    emit smartTrackChanged();
    showToast(tr("Saved playlist: %1").arg(channel.title), QStringLiteral("success"));
    return channel.id;
}

bool Backend::removeSmartChannel(const QString &channelId) {
    for (int i = 0; i < m_smartChannels.size(); ++i) {
        if (m_smartChannels[i].id == channelId) {
            const QString removedTitle = m_smartChannels[i].title;
            pushUndoSnapshot(tr("Delete \"%1\"").arg(removedTitle));
            m_smartChannels.removeAt(i);
            if (m_editorChannelId == channelId)
                closePlaylistEditor();
            saveSmartChannels();
            rebuildChannels();
            showToast(tr("Removed \"%1\" (Ctrl+Z to undo)").arg(removedTitle));
            return true;
        }
    }
    return false;
}

int Backend::appendItemsToSmartChannel(const QString &channelId, const QList<MediaItem> &items) {
    SmartChannel *sc = findSmartChannelMut(channelId);
    if (!sc)
        return 0;

    QSet<QString> existing;
    for (const MediaItem &m : sc->items)
        existing.insert(m.canonicalKey());

    int added = 0;
    QSet<QString> conns(sc->connectors.begin(), sc->connectors.end());
    for (const MediaItem &item : items) {
        const QString key = item.canonicalKey();
        if (!key.isEmpty() && existing.contains(key))
            continue;
        if (!key.isEmpty())
            existing.insert(key);
        sc->items.append(item);
        if (!item.connector.isEmpty())
            conns.insert(item.connector);
        ++added;
    }
    if (added == 0)
        return 0;

    sc->connectors = conns.values();
    sc->updatedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    refreshSmartChannelSubtitle(*sc);
    saveSmartChannels();
    rebuildChannels();
    if (m_editorChannelId == channelId) {
        m_editorModel.setItems(sc->items);
        emit editorChanged();
    }
    emit smartTrackChanged();
    return added;
}

QString Backend::createPlaylist(const QString &title, const QString &folder) {
    SmartChannel sc;
    sc.title = title.trimmed().isEmpty() ? tr("New Playlist") : title.trimmed().left(120);
    sc.folder = folder.trimmed().left(60);
    sc.playMode = QStringLiteral("sequential");
    return saveSmartChannel(sc);
}

bool Backend::updatePlaylistMeta(const QString &channelId, const QString &title, const QString &folder,
                                 const QString &playMode, const QString &description, const QString &genre,
                                 const QString &mood, const QString &tagsCsv, const QString &curatorNote) {
    SmartChannel *sc = findSmartChannelMut(channelId);
    if (!sc)
        return false;
    const QString cleanedTitle = title.trimmed().left(120);
    if (!cleanedTitle.isEmpty())
        sc->title = cleanedTitle;
    sc->folder = folder.trimmed().left(60);
    const QString mode = playMode.trimmed().toLower();
    if (mode == QStringLiteral("sequential") || mode == QStringLiteral("shuffle") || mode == QStringLiteral("loop"))
        sc->playMode = mode;
    if (!description.isNull())
        sc->description = description.trimmed().left(600);
    if (!genre.isNull())
        sc->genre = genre.trimmed().left(48);
    if (!mood.isNull())
        sc->mood = mood.trimmed().left(48);
    if (!tagsCsv.isNull()) {
        QStringList nextTags;
        for (const QString &part : tagsCsv.split(QRegularExpression(QStringLiteral("[,;]")))) {
            const QString t = part.trimmed().toLower().left(32);
            if (t.size() >= 2 && !nextTags.contains(t) && nextTags.size() < 12)
                nextTags.append(t);
        }
        sc->tags = nextTags;
    }
    if (!curatorNote.isNull())
        sc->curatorNote = curatorNote.trimmed().left(400);
    sc->updatedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    refreshSmartChannelSubtitle(*sc);
    saveSmartChannels();
    rebuildChannels();
    if (m_editorChannelId == channelId)
        emit editorChanged();
    return true;
}

bool Backend::reorderSmartChannels(const QString &sourceId, const QString &targetId) {
    if (sourceId == targetId || sourceId.isEmpty() || targetId.isEmpty())
        return false;
    int srcIdx = -1;
    int dstIdx = -1;
    for (int i = 0; i < m_smartChannels.size(); ++i) {
        if (m_smartChannels.at(i).id == sourceId)
            srcIdx = i;
        if (m_smartChannels.at(i).id == targetId)
            dstIdx = i;
    }
    if (srcIdx < 0 || dstIdx < 0 || srcIdx == dstIdx)
        return false;

    pushUndoSnapshot(tr("Reorder playlists"));
    m_smartChannels.move(srcIdx, dstIdx);
    saveSmartChannels();
    rebuildChannels();
    showToast(tr("Reordered playlists"));
    return true;
}

bool Backend::reorderSmartChannelOrder(const QStringList &orderedIds) {
    if (m_smartChannels.size() < 2 || orderedIds.isEmpty())
        return false;
    QList<SmartChannel> reordered;
    reordered.reserve(m_smartChannels.size());
    QSet<QString> placed;
    for (const QString &rawId : orderedIds) {
        const QString id = rawId.trimmed();
        if (id.isEmpty() || placed.contains(id))
            continue;
        if (const SmartChannel *sc = findSmartChannel(id)) {
            reordered.append(*sc);
            placed.insert(id);
        }
    }
    if (reordered.isEmpty())
        return false;
    for (const SmartChannel &sc : m_smartChannels) {
        if (!placed.contains(sc.id))
            reordered.append(sc);
    }
    bool changed = false;
    for (int i = 0; i < m_smartChannels.size(); ++i) {
        if (m_smartChannels.at(i).id != reordered.at(i).id) {
            changed = true;
            break;
        }
    }
    if (!changed)
        return false;

    pushUndoSnapshot(tr("Reorder playlists"));
    m_smartChannels = std::move(reordered);
    saveSmartChannels();
    rebuildChannels();
    showToast(tr("Reordered playlists"));
    return true;
}

bool Backend::moveSmartChannelTrack(const QString &channelId, int fromIndex, int toIndex) {
    SmartChannel *sc = findSmartChannelMut(channelId);
    if (!sc)
        return false;
    const int n = static_cast<int>(sc->items.size());
    if (fromIndex < 0 || fromIndex >= n || toIndex < 0 || toIndex >= n || fromIndex == toIndex)
        return false;

    pushUndoSnapshot(tr("Reorder track"));
    sc = findSmartChannelMut(channelId);
    sc->items.move(fromIndex, toIndex);
    if (sc->cursor == fromIndex) {
        sc->cursor = toIndex;
    } else if (fromIndex < sc->cursor && toIndex >= sc->cursor) {
        --sc->cursor;
    } else if (fromIndex > sc->cursor && toIndex <= sc->cursor) {
        ++sc->cursor;
    }
    sc->cursor = qBound(0, sc->cursor, n - 1);
    sc->updatedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    refreshSmartChannelSubtitle(*sc);
    saveSmartChannels();
    rebuildChannels();
    if (m_editorChannelId == channelId) {
        m_editorModel.setItems(sc->items);
        emit editorChanged();
    }
    emit smartTrackChanged();
    return true;
}

bool Backend::reorderSmartChannelTracks(const QString &channelId, const QList<int> &newOrder) {
    SmartChannel *sc = findSmartChannelMut(channelId);
    if (!sc)
        return false;
    const int n = static_cast<int>(sc->items.size());
    if (n < 2 || newOrder.size() != n)
        return false;

    QVector<bool> seen(n, false);
    bool changed = false;
    for (int i = 0; i < n; ++i) {
        const int idx = newOrder.at(i);
        if (idx < 0 || idx >= n || seen.at(idx))
            return false;
        seen[idx] = true;
        if (idx != i)
            changed = true;
    }
    if (!changed)
        return false;

    pushUndoSnapshot(tr("Reorder track"));
    sc = findSmartChannelMut(channelId);
    const int oldCursor = qBound(0, sc->cursor, n - 1);
    QList<MediaItem> reordered;
    reordered.reserve(n);
    int nextCursor = 0;
    for (int i = 0; i < n; ++i) {
        const int srcIdx = newOrder.at(i);
        if (srcIdx == oldCursor)
            nextCursor = i;
        reordered.append(sc->items.at(srcIdx));
    }
    sc->items = std::move(reordered);
    sc->cursor = nextCursor;
    sc->updatedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    refreshSmartChannelSubtitle(*sc);
    saveSmartChannels();
    rebuildChannels();
    if (m_editorChannelId == channelId) {
        m_editorModel.setItems(sc->items);
        emit editorChanged();
    }
    emit smartTrackChanged();
    return true;
}

bool Backend::sortSmartChannelTracks(const QString &channelId, const QString &sortBy) {
    SmartChannel *sc = findSmartChannelMut(channelId);
    if (!sc)
        return false;
    const int n = static_cast<int>(sc->items.size());
    if (n < 2)
        return false;

    const QString mode = sortBy.trimmed().toLower();
    QList<int> order;
    order.reserve(n);
    for (int i = 0; i < n; ++i)
        order.append(i);

    if (mode == QStringLiteral("title")) {
        std::stable_sort(order.begin(), order.end(), [sc](int a, int b) {
            return sc->items.at(a).title.compare(sc->items.at(b).title, Qt::CaseInsensitive) < 0;
        });
    } else if (mode == QStringLiteral("creator")) {
        std::stable_sort(order.begin(), order.end(), [sc](int a, int b) {
            const int cmp = sc->items.at(a).creator.compare(sc->items.at(b).creator, Qt::CaseInsensitive);
            if (cmp != 0)
                return cmp < 0;
            return sc->items.at(a).title.compare(sc->items.at(b).title, Qt::CaseInsensitive) < 0;
        });
    } else if (mode == QStringLiteral("duration")) {
        std::stable_sort(order.begin(), order.end(), [sc](int a, int b) {
            return sc->items.at(a).durationSec < sc->items.at(b).durationSec;
        });
    } else if (mode == QStringLiteral("reverse")) {
        std::reverse(order.begin(), order.end());
    } else if (mode == QStringLiteral("interleave_creators")) {
        struct CreatorBucket {
            QString key;
            QList<int> indices;
        };
        QList<CreatorBucket> buckets;
        QHash<QString, int> bucketPos;
        for (int i = 0; i < n; ++i) {
            QString c = sc->items.at(i).creator.trimmed().toLower();
            if (c.isEmpty())
                c = QStringLiteral("unknown-%1").arg(i);
            const int pos = bucketPos.value(c, -1);
            if (pos < 0) {
                bucketPos.insert(c, static_cast<int>(buckets.size()));
                buckets.append(CreatorBucket{c, {i}});
            } else {
                buckets[pos].indices.append(i);
            }
        }
        order.clear();
        QString lastKey;
        while (order.size() < n) {
            int best = -1;
            for (int i = 0; i < buckets.size(); ++i) {
                if (buckets.at(i).indices.isEmpty())
                    continue;
                if (buckets.at(i).key == lastKey)
                    continue;
                if (best < 0 || buckets.at(i).indices.size() > buckets.at(best).indices.size())
                    best = i;
            }
            if (best < 0) {
                for (int i = 0; i < buckets.size(); ++i) {
                    if (!buckets.at(i).indices.isEmpty()) {
                        best = i;
                        break;
                    }
                }
            }
            if (best < 0)
                break;
            order.append(buckets[best].indices.takeFirst());
            lastKey = buckets.at(best).key;
        }
    } else {
        return false;
    }

    return reorderSmartChannelTracks(channelId, order);
}

bool Backend::shuffleSmartChannel(const QString &channelId, bool keepCurrentFirst, bool setPlayModeShuffle) {
    SmartChannel *sc = findSmartChannelMut(channelId);
    if (!sc)
        return false;
    const int n = static_cast<int>(sc->items.size());
    if (n < 2 && !setPlayModeShuffle)
        return false;

    pushUndoSnapshot(tr("Shuffle playlist"));
    sc = findSmartChannelMut(channelId);
    if (n >= 2) {
        auto *rng = QRandomGenerator::global();
        int startIdx = 0;
        if (keepCurrentFirst) {
            const int cur = qBound(0, sc->cursor, n - 1);
            if (cur != 0)
                sc->items.swapItemsAt(0, cur);
            sc->cursor = 0;
            startIdx = 1;
        } else {
            sc->cursor = 0;
        }
        for (int i = n - 1; i > startIdx; --i) {
            const int j = startIdx + rng->bounded(i - startIdx + 1);
            sc->items.swapItemsAt(i, j);
        }
    }
    if (setPlayModeShuffle)
        sc->playMode = QStringLiteral("shuffle");

    sc->updatedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    refreshSmartChannelSubtitle(*sc);
    saveSmartChannels();
    rebuildChannels();
    if (m_editorChannelId == channelId) {
        m_editorModel.setItems(sc->items);
        emit editorChanged();
    }
    emit smartTrackChanged();
    if (n >= 2)
        showToast(tr("Shuffled %Ln items", "", n));
    return true;
}

int Backend::removeSmartChannelTracks(const QString &channelId, const QList<int> &indices,
                                      const QStringList &sourceUris) {
    SmartChannel *sc = findSmartChannelMut(channelId);
    if (!sc || sc->items.isEmpty())
        return 0;

    QSet<int> removeIdxSet;
    const int n = static_cast<int>(sc->items.size());
    for (int idx : indices) {
        if (idx >= 0 && idx < n)
            removeIdxSet.insert(idx);
    }
    QSet<QString> uriSet;
    for (const QString &u : sourceUris) {
        const QString clean = u.trimmed();
        if (!clean.isEmpty())
            uriSet.insert(clean);
    }
    if (!uriSet.isEmpty()) {
        for (int i = 0; i < n; ++i) {
            const MediaItem &m = sc->items.at(i);
            if (uriSet.contains(m.sourceUri.trimmed()) || uriSet.contains(m.id.trimmed()))
                removeIdxSet.insert(i);
        }
    }
    if (removeIdxSet.isEmpty())
        return 0;

    pushUndoSnapshot(tr("Remove track"));
    sc = findSmartChannelMut(channelId);
    const int oldCursor = qBound(0, sc->cursor, n - 1);
    QList<MediaItem> kept;
    kept.reserve(n - removeIdxSet.size());
    int nextCursor = 0;
    for (int i = 0; i < n; ++i) {
        if (removeIdxSet.contains(i))
            continue;
        if (i < oldCursor)
            ++nextCursor;
        kept.append(sc->items.at(i));
    }
    const int removed = n - static_cast<int>(kept.size());
    sc->items = std::move(kept);
    sc->cursor = sc->items.isEmpty() ? 0 : qBound(0, nextCursor, static_cast<int>(sc->items.size()) - 1);
    sc->updatedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    refreshSmartChannelSubtitle(*sc);
    saveSmartChannels();
    rebuildChannels();
    if (m_editorChannelId == channelId) {
        m_editorModel.setItems(sc->items);
        emit editorChanged();
    }
    emit smartTrackChanged();
    return removed;
}

int Backend::deduplicateSmartChannel(const QString &channelId) {
    SmartChannel *sc = findSmartChannelMut(channelId);
    if (!sc || sc->items.size() < 2)
        return 0;

    QSet<QString> seen;
    QList<MediaItem> unique;
    unique.reserve(sc->items.size());
    const int oldCursor = qBound(0, sc->cursor, static_cast<int>(sc->items.size()) - 1);
    int nextCursor = 0;
    for (int i = 0; i < sc->items.size(); ++i) {
        const MediaItem &m = sc->items.at(i);
        const QString key = m.canonicalKey();
        if (!key.isEmpty() && seen.contains(key))
            continue;
        if (!key.isEmpty())
            seen.insert(key);
        if (i < oldCursor)
            ++nextCursor;
        unique.append(m);
    }
    const int removed = static_cast<int>(sc->items.size() - unique.size());
    if (removed <= 0)
        return 0;

    pushUndoSnapshot(tr("Deduplicate playlist"));
    sc = findSmartChannelMut(channelId);
    sc->items = std::move(unique);
    sc->cursor = sc->items.isEmpty() ? 0 : qBound(0, nextCursor, static_cast<int>(sc->items.size()) - 1);
    sc->updatedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    refreshSmartChannelSubtitle(*sc);
    saveSmartChannels();
    rebuildChannels();
    if (m_editorChannelId == channelId) {
        m_editorModel.setItems(sc->items);
        emit editorChanged();
    }
    emit smartTrackChanged();
    showToast(tr("Removed %Ln duplicate tracks", "", removed), QStringLiteral("success"));
    return removed;
}

bool Backend::playSmartChannelTrack(const QString &channelId, int trackIndex, bool fromAgent) {
    SmartChannel *sc = findSmartChannelMut(channelId);
    if (!sc || trackIndex < 0 || trackIndex >= sc->items.size())
        return false;
    sc->cursor = trackIndex;
    saveSmartChannels();
    return tuneChannelById(sc->id, fromAgent);
}

bool Backend::mergePlaylists(const QString &sourceId, const QString &targetId, bool removeSource) {
    if (sourceId == targetId || sourceId.isEmpty() || targetId.isEmpty())
        return false;
    int srcIdx = -1;
    int dstIdx = -1;
    for (int i = 0; i < m_smartChannels.size(); ++i) {
        if (m_smartChannels.at(i).id == sourceId)
            srcIdx = i;
        if (m_smartChannels.at(i).id == targetId)
            dstIdx = i;
    }
    if (srcIdx < 0 || dstIdx < 0)
        return false;

    const SmartChannel srcCopy = m_smartChannels.at(srcIdx);
    const QString dstTitle = m_smartChannels.at(dstIdx).title;
    pushUndoSnapshot(tr("Merge \"%1\" into \"%2\"").arg(srcCopy.title, dstTitle));

    SmartChannel &dst = m_smartChannels[dstIdx];
    QSet<QString> existing;
    for (const MediaItem &m : dst.items)
        existing.insert(m.canonicalKey());

    int added = 0;
    QSet<QString> conns(dst.connectors.begin(), dst.connectors.end());
    QSet<QString> tags(dst.tags.begin(), dst.tags.end());
    for (const MediaItem &m : srcCopy.items) {
        const QString key = m.canonicalKey();
        if (!key.isEmpty() && existing.contains(key))
            continue;
        if (!key.isEmpty())
            existing.insert(key);
        dst.items.append(m);
        if (!m.connector.isEmpty())
            conns.insert(m.connector);
        ++added;
    }
    for (const QString &t : srcCopy.tags)
        tags.insert(t);
    dst.connectors = conns.values();
    dst.tags = tags.values();
    dst.updatedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    refreshSmartChannelSubtitle(dst);

    if (removeSource) {
        m_smartChannels.removeAt(srcIdx);
        if (m_editorChannelId == sourceId)
            closePlaylistEditor();
    }

    saveSmartChannels();
    rebuildChannels();
    if (m_editorChannelId == targetId) {
        if (const SmartChannel *updated = findSmartChannel(targetId))
            m_editorModel.setItems(updated->items);
        emit editorChanged();
    }
    emit smartTrackChanged();
    showToast(tr("Merged \"%1\" into \"%2\" (+%3 tracks · Ctrl+Z to undo)").arg(srcCopy.title, dstTitle).arg(added),
              QStringLiteral("success"));
    return true;
}

bool Backend::deleteSmartChannel(const QString &channelId) {
    return removeSmartChannel(channelId);
}

bool Backend::undoLastPlaylistChange() {
    if (m_undoStack.isEmpty())
        return false;
    const UndoSnapshot snap = m_undoStack.takeLast();
    m_smartChannels = snap.channels;
    saveSmartChannels();
    rebuildChannels();
    if (!m_editorChannelId.isEmpty()) {
        if (const SmartChannel *sc = findSmartChannel(m_editorChannelId))
            m_editorModel.setItems(sc->items);
        else
            closePlaylistEditor();
        emit editorChanged();
    }
    emit smartTrackChanged();
    emit undoChanged();
    showToast(tr("Undid: %1").arg(snap.label));
    return true;
}

bool Backend::openPlaylistEditor(const QString &channelId) {
    const SmartChannel *sc = findSmartChannel(channelId);
    if (!sc)
        return false;
    ++m_healthGen;
    m_editorChannelId = sc->id;
    m_editorHealthChecking = false;
    m_editorBusy = false;
    m_editorModel.setItems(sc->items);
    emit editorChanged();
    return true;
}

void Backend::closePlaylistEditor() {
    ++m_healthGen;
    m_editorChannelId.clear();
    m_editorHealthChecking = false;
    m_editorBusy = false;
    m_editorModel.clear();
    emit editorChanged();
}

void Backend::syncEditorToSmartChannel() {
    SmartChannel *sc = findSmartChannelMut(m_editorChannelId);
    if (!sc)
        return;
    sc->items = m_editorModel.items();
    if (sc->items.isEmpty())
        sc->cursor = 0;
    else
        sc->cursor = qBound(0, sc->cursor, static_cast<int>(sc->items.size()) - 1);
    sc->updatedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    refreshSmartChannelSubtitle(*sc);
    saveSmartChannels();
    rebuildChannels();
    emit smartTrackChanged();
    emit editorChanged();
}

void Backend::editorMoveItem(int from, int to) {
    if (m_editorChannelId.isEmpty() || from == to)
        return;
    const QList<SmartChannel> backup = m_smartChannels;
    if (m_editorModel.moveItem(from, to)) {
        m_undoStack.append(UndoSnapshot{tr("Reorder track"), backup});
        while (m_undoStack.size() > kMaxUndoDepth)
            m_undoStack.removeFirst();
        emit undoChanged();
        syncEditorToSmartChannel();
    }
}

void Backend::editorRemoveItem(int row) {
    if (m_editorChannelId.isEmpty())
        return;
    const QList<SmartChannel> backup = m_smartChannels;
    if (m_editorModel.removeItem(row)) {
        m_undoStack.append(UndoSnapshot{tr("Remove track"), backup});
        while (m_undoStack.size() > kMaxUndoDepth)
            m_undoStack.removeFirst();
        emit undoChanged();
        syncEditorToSmartChannel();
    }
}

bool Backend::editorAddTrackUrl(const QString &url, const QString &title) {
    if (m_editorChannelId.isEmpty())
        return false;
    const QString cleanedUrl = url.trimmed();
    if (!PlaylistCodec::isSafeExternalUrl(cleanedUrl, false)) {
        showToast(tr("Enter a valid public https:// video or stream URL"), QStringLiteral("error"));
        return false;
    }

    const QUrl parsed(cleanedUrl);
    const QString host = parsed.host().toLower();
    QString connector = QStringLiteral("iptv");
    if (host.contains(QStringLiteral("youtube.com")) || host.contains(QStringLiteral("youtu.be")))
        connector = QStringLiteral("youtube");
    else if (host.contains(QStringLiteral("archive.org")))
        connector = QStringLiteral("archive");
    else if (host.contains(QStringLiteral("media.ccc.de")))
        connector = QStringLiteral("ccc");
    else if (host.contains(QStringLiteral("peertube")) || parsed.path().contains(QStringLiteral("/videos/watch/")))
        connector = QStringLiteral("peertube");

    MediaItem item;
    item.id = QStringLiteral("usr-%1").arg(QDateTime::currentMSecsSinceEpoch());
    item.connector = connector;
    item.sourceUri = cleanedUrl;
    if (cleanedUrl.endsWith(QStringLiteral(".m3u8"), Qt::CaseInsensitive)
        || cleanedUrl.endsWith(QStringLiteral(".mp4"), Qt::CaseInsensitive)
        || cleanedUrl.endsWith(QStringLiteral(".webm"), Qt::CaseInsensitive)) {
        item.playableUrl = cleanedUrl;
    }
    item.title = title.trimmed().isEmpty() ? (host + QStringLiteral(" · ") + parsed.fileName()) : title.trimmed().left(160);
    if (item.title.endsWith(QStringLiteral(" · ")))
        item.title = host;
    item.creator = host;

    const QList<SmartChannel> backup = m_smartChannels;
    const int added = m_editorModel.appendItems({item}, true);
    if (added == 0) {
        showToast(tr("That track is already in this playlist"));
        return false;
    }
    m_undoStack.append(UndoSnapshot{tr("Add track"), backup});
    while (m_undoStack.size() > kMaxUndoDepth)
        m_undoStack.removeFirst();
    emit undoChanged();
    syncEditorToSmartChannel();
    showToast(tr("Added track to playlist"), QStringLiteral("success"));
    return true;
}

void Backend::editorShuffle() {
    if (m_editorChannelId.isEmpty() || m_editorModel.count() < 2)
        return;
    pushUndoSnapshot(tr("Shuffle playlist"));
    m_editorModel.shuffle();
    syncEditorToSmartChannel();
    showToast(tr("Shuffled %Ln items", "", m_editorModel.count()));
}

void Backend::editorDeduplicate() {
    if (m_editorChannelId.isEmpty())
        return;
    const QList<SmartChannel> backup = m_smartChannels;
    const int removed = m_editorModel.deduplicate();
    if (removed > 0) {
        m_undoStack.append(UndoSnapshot{tr("Deduplicate playlist"), backup});
        while (m_undoStack.size() > kMaxUndoDepth)
            m_undoStack.removeFirst();
        emit undoChanged();
        syncEditorToSmartChannel();
        showToast(tr("Removed %Ln duplicate tracks", "", removed), QStringLiteral("success"));
    } else {
        showToast(tr("No duplicate tracks found"));
    }
}

void Backend::editorPlayItem(int row) {
    SmartChannel *sc = findSmartChannelMut(m_editorChannelId);
    if (!sc || row < 0 || row >= sc->items.size())
        return;
    sc->cursor = row;
    saveSmartChannels();
    tuneChannelById(sc->id, false);
}

void Backend::editorCheckLinks() {
    if (m_editorChannelId.isEmpty() || m_editorModel.count() == 0 || m_editorHealthChecking)
        return;
    const int gen = ++m_healthGen;
    m_editorHealthChecking = true;
    emit editorChanged();

    struct HealthQueueState {
        QList<MediaItem> items;
        int nextIdx = 0;
        int remaining = 0;
        int deadCount = 0;
        std::function<void()> pump;
    };
    auto state = std::make_shared<HealthQueueState>();
    state->items = m_editorModel.items();
    state->remaining = static_cast<int>(state->items.size());

    for (const MediaItem &item : state->items)
        m_editorModel.setHealthStatusByKey(item.canonicalKey(), QStringLiteral("checking"));

    QPointer<Backend> self(this);
    std::weak_ptr<HealthQueueState> weakState = state;
    state->pump = [self, gen, weakState]() {
        auto state = weakState.lock();
        if (!state)
            return;
        if (!self || gen != self->m_healthGen) {
            state->pump = nullptr;
            return;
        }
        if (state->nextIdx >= state->items.size())
            return;
        const MediaItem item = state->items.at(state->nextIdx++);
        const QString key = item.canonicalKey();

        auto finishItem = [self, gen, state, key](bool ok) {
            if (!self || gen != self->m_healthGen) {
                state->pump = nullptr;
                return;
            }
            self->m_editorModel.setHealthStatusByKey(key, ok ? QStringLiteral("ok") : QStringLiteral("dead"));
            if (!ok)
                ++state->deadCount;
            if (--state->remaining <= 0) {
                state->pump = nullptr;
                self->m_editorHealthChecking = false;
                emit self->editorChanged();
                self->showToast(state->deadCount == 0
                                    ? tr("All links healthy")
                                    : tr("Link check finished · %Ln unreachable", "", state->deadCount),
                                state->deadCount == 0 ? QStringLiteral("success") : QStringLiteral("info"));
                return;
            }
            if (state->pump)
                state->pump();
        };

        if (!item.playableUrl.isEmpty()) {
            self->m_connectors.probeStreamAsync(item.playableUrl,
                                                [finishItem](bool ok, int, const QString &) { finishItem(ok); });
        } else {
            self->m_connectors.resolvePlayableUrlAsync(
                item, [finishItem](bool ok, const QUrl &u, const QString &) { finishItem(ok && u.isValid()); });
        }
    };

    constexpr int kMaxConcurrentHealthChecks = 4;
    const int initial = qMin(kMaxConcurrentHealthChecks, static_cast<int>(state->items.size()));
    for (int i = 0; i < initial; ++i)
        state->pump();
}

void Backend::editorExpandWithBezz() {
    const SmartChannel *sc = findSmartChannel(m_editorChannelId);
    if (!sc || m_editorBusy)
        return;

    const QString targetId = sc->id;
    const QList<MediaItem> seeds = sc->items;
    const QString fallbackQuery = sc->query.isEmpty() ? sc->title : sc->query;

    m_editorBusy = true;
    emit editorChanged();

    QPointer<Backend> self(this);
    m_connectors.expandFromSeedsAsync(
        seeds, fallbackQuery, 6, [self, targetId](const QList<MediaItem> &fresh, const QString &note) {
            if (!self)
                return;
            self->m_editorBusy = false;
            if (fresh.isEmpty()) {
                emit self->editorChanged();
                self->showToast(tr("Bezz found no additional tracks right now"));
                return;
            }
            const QList<SmartChannel> backup = self->m_smartChannels;
            const int added = self->appendItemsToSmartChannel(targetId, fresh);
            if (added > 0) {
                self->m_undoStack.append(UndoSnapshot{tr("Expand playlist with Bezz"), backup});
                while (self->m_undoStack.size() > kMaxUndoDepth)
                    self->m_undoStack.removeFirst();
                emit self->undoChanged();
            }
            emit self->editorChanged();
            self->showToast(tr("Bezz added +%1 tracks (%2)").arg(added).arg(note.isEmpty() ? tr("open sources") : note),
                            QStringLiteral("success"));
        });
}

QString Backend::shareLinkFor(const QString &channelId) const {
    const SmartChannel *sc = findSmartChannel(channelId);
    return sc ? PlaylistCodec::encodeShareUri(*sc) : QString();
}

QVariantMap Backend::playlistSummary(const QString &channelId) const {
    const SmartChannel *sc = findSmartChannel(channelId);
    if (!sc)
        return {};
    QVariantMap m = sc->toVariantMap();
    m.insert(QStringLiteral("totalDurationLabel"), PlaylistCodec::formatTotalDuration(sc->totalDurationSec()));
    m.insert(QStringLiteral("domains"), PlaylistCodec::extractUniqueDomains(*sc));
    m.insert(QStringLiteral("shareUri"), PlaylistCodec::encodeShareUri(*sc));
    return m;
}

bool Backend::copyShareLink(const QString &channelId) {
    const QString link = shareLinkFor(channelId);
    if (link.isEmpty())
        return false;
    if (QClipboard *cb = QGuiApplication::clipboard())
        cb->setText(link);
    showToast(tr("Share link copied to clipboard"), QStringLiteral("success"));
    return true;
}

QString Backend::exportPlaylistFile(const QString &channelId, const QString &format) {
    const SmartChannel *sc = findSmartChannel(channelId);
    if (!sc)
        return {};
    QString dir = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    if (dir.isEmpty())
        dir = QDir::homePath();
    QDir().mkpath(dir);

    const QString slug = PlaylistCodec::slugifyFilename(sc->title);
    const bool isJson = format.trimmed().toLower() == QStringLiteral("json");
    const QString filename = slug + (isJson ? QStringLiteral(".aimvc.json") : QStringLiteral(".m3u8"));
    const QString fullPath = dir + QLatin1Char('/') + filename;
    const QByteArray payload = isJson ? PlaylistCodec::toBundleJson(*sc) : PlaylistCodec::toExtendedM3u8(*sc).toUtf8();

    if (!omarchy::fs::writeAtomicFile(fullPath, payload)) {
        showToast(tr("Could not export playlist file"), QStringLiteral("error"));
        return {};
    }
    showToast(tr("Exported %1 to Downloads").arg(filename), QStringLiteral("success"));
    return fullPath;
}

void Backend::setCommunityFeedCursor(const QString &cursorIso) {
    const QString cleaned = cursorIso.trimmed();
    if (cleaned.isEmpty() || m_communityFeedCursor == cleaned)
        return;
    m_communityFeedCursor = cleaned;
    saveConfig();
}

void Backend::publishPlaylistGist(const QString &channelId) {
    const SmartChannel *sc = findSmartChannel(channelId);
    if (!sc || m_shareGistBusy)
        return;
    m_shareGistBusy = true;
    m_lastGistUrl.clear();
    emit shareChanged();

    QPointer<Backend> self(this);
    PlaylistCodec::publishGistAsync(
        *sc,
        [self](bool ok, const QString &gistUrl, const QString &err) {
            if (!self)
                return;
            self->m_shareGistBusy = false;
            if (ok && !gistUrl.isEmpty()) {
                self->m_lastGistUrl = gistUrl;
                if (QClipboard *cb = QGuiApplication::clipboard())
                    cb->setText(gistUrl);
                self->showToast(tr("Published Gist & copied URL"), QStringLiteral("success"));
            } else {
                self->showToast(err.isEmpty() ? tr("Gist publish failed") : err, QStringLiteral("error"));
            }
            emit self->shareChanged();
        },
        this);
}

void Backend::publishPlaylistToHub(const QString &channelId, const QString &authorHandle,
                                   const QString &description, const QString &tagsCsv) {
    const SmartChannel *sc = findSmartChannel(channelId);
    if (!sc || m_communityShareBusy)
        return;

    if (!enrolled()) {
        showToast(tr("Enroll this Omarchy machine to share playlists in the Community Hub"), QStringLiteral("info"));
        emit enrollmentRequiredForSharing();
        return;
    }

    const SmartChannel scCopy = *sc;
    m_communityShareBusy = true;
    m_lastCommunityShareUrl.clear();
    emit shareChanged();

    QString handle = authorHandle.trimmed();
    if (handle.isEmpty() && !m_enrolledEmail.isEmpty())
        handle = m_enrolledEmail.section(QLatin1Char('@'), 0, 0);

    QStringList tags;
    for (const QString &part : tagsCsv.split(QRegularExpression(QStringLiteral("[,;]")))) {
        const QString t = part.trimmed();
        if (!t.isEmpty())
            tags.append(t);
    }

    ensureSentinelAccessToken([this, scCopy, handle, description, tags](bool tokOk, const QString &token,
                                                                        const QString &tokErr) {
        if (!tokOk || token.isEmpty()) {
            m_communityShareBusy = false;
            emit shareChanged();
            showToast(tokErr.isEmpty() ? tr("Verify your machine enrollment to share playlists.") : tokErr,
                      QStringLiteral("error"));
            emit enrollmentRequiredForSharing();
            return;
        }
        m_playlistHub.publishPlaylistAsync(
            scCopy, handle, description, tags, token,
            [this](bool ok, const QJsonObject &payload, const QString &err) {
                m_communityShareBusy = false;
                const QJsonObject pl = payload.value(QStringLiteral("playlist")).toObject();
                const QString url = pl.value(QStringLiteral("url")).toString().trimmed();
                if (ok && !url.isEmpty()) {
                    m_lastCommunityShareUrl = url;
                    if (QClipboard *cb = QGuiApplication::clipboard())
                        cb->setText(url);
                    showToast(tr("Published to Community Hub & copied link"), QStringLiteral("success"));
                } else {
                    showToast(err.isEmpty() ? tr("Community Hub publish failed") : err, QStringLiteral("error"));
                }
                emit shareChanged();
            },
            m_enrolledDeviceId, m_enrolledCreatorDid);
    });
}

void Backend::refreshCommunityPlaylists(const QString &query, const QString &tag, const QString &genre,
                                        bool featuredOnly, const QString &sort) {
    const int gen = ++m_communitySearchGen;
    m_communityLoading = true;
    m_communityError.clear();
    emit communityHubChanged();

    QPointer<Backend> self(this);
    m_playlistHub.searchPlaylistsAsync(
        query, tag, genre, QString(), featuredOnly, sort, 24,
        [self, gen](bool ok, const QJsonObject &payload, const QString &err) {
            if (!self || gen != self->m_communitySearchGen)
                return;
            self->m_communityLoading = false;
            if (!ok) {
                self->m_communityError = err.isEmpty() ? tr("Could not reach the Community Hub.") : err;
                emit self->communityHubChanged();
                return;
            }
            QVariantList list;
            for (const QJsonValue &v : payload.value(QStringLiteral("playlists")).toArray())
                list.append(v.toObject().toVariantMap());
            self->m_communityPlaylists = list;
            self->m_communityError.clear();
            emit self->communityHubChanged();
        });
}

void Backend::importCommunityPlaylist(const QString &idOrSlug, bool tuneNow) {
    m_playlistHub.fetchPlaylistAsync(
        idOrSlug, true, [this, tuneNow](bool ok, const SmartChannel &ch, const QJsonObject &, const QString &err) {
            if (!ok) {
                showToast(err.isEmpty() ? tr("Could not import community playlist") : err, QStringLiteral("error"));
                return;
            }
            const QString savedId = saveSmartChannel(ch);
            showToast(tr("Imported \"%1\" (%Ln tracks)", "", static_cast<int>(ch.items.size())).arg(ch.title),
                      QStringLiteral("success"));
            if (tuneNow && !savedId.isEmpty())
                tuneChannelById(savedId, false);
        });
}

void Backend::rateCommunityPlaylist(const QString &idOrSlug, int score) {
    if (!enrolled()) {
        showToast(tr("Enroll this Omarchy machine to rate community playlists"), QStringLiteral("info"));
        emit enrollmentRequiredForSharing();
        return;
    }
    const int clamped = qBound(1, score, 5);
    ensureSentinelAccessToken([this, idOrSlug, clamped](bool tokOk, const QString &token, const QString &tokErr) {
        if (!tokOk || token.isEmpty()) {
            showToast(tokErr.isEmpty() ? tr("Verify your machine enrollment to rate playlists.") : tokErr,
                      QStringLiteral("error"));
            emit enrollmentRequiredForSharing();
            return;
        }
        m_playlistHub.ratePlaylistAsync(
            idOrSlug, clamped, token, m_enrolledDeviceId, m_enrolledCreatorDid,
            [this, idOrSlug](bool ok, const QJsonObject &payload, const QString &err) {
                if (!ok) {
                    showToast(err.isEmpty() ? tr("Could not submit rating") : err, QStringLiteral("error"));
                    return;
                }
                const double avg = payload.value(QStringLiteral("ratingAvg")).toDouble();
                const int cnt = payload.value(QStringLiteral("ratingCount")).toInt();
                for (int i = 0; i < m_communityPlaylists.size(); ++i) {
                    QVariantMap row = m_communityPlaylists.at(i).toMap();
                    if (row.value(QStringLiteral("id")).toString() == idOrSlug
                        || row.value(QStringLiteral("slug")).toString() == idOrSlug) {
                        row.insert(QStringLiteral("ratingAvg"), avg);
                        row.insert(QStringLiteral("ratingCount"), cnt);
                        m_communityPlaylists[i] = row;
                        break;
                    }
                }
                emit communityHubChanged();
                showToast(tr("Rating saved (%1★)").arg(QString::number(avg, 'f', 1)), QStringLiteral("success"));
            });
    });
}

void Backend::loadCommunityComments(const QString &idOrSlug) {
    m_activeCommentsPlaylistId = idOrSlug;
    m_communityCommentsLoading = true;
    m_communityComments.clear();
    emit communityHubChanged();

    m_playlistHub.fetchCommentsAsync(idOrSlug, 30, [this, idOrSlug](bool ok, const QJsonObject &payload, const QString &) {
        if (m_activeCommentsPlaylistId != idOrSlug)
            return;
        m_communityCommentsLoading = false;
        if (ok) {
            QVariantList list;
            for (const QJsonValue &v : payload.value(QStringLiteral("comments")).toArray())
                list.append(v.toObject().toVariantMap());
            m_communityComments = list;
        }
        emit communityHubChanged();
    });
}

void Backend::commentCommunityPlaylist(const QString &idOrSlug, const QString &body) {
    if (!enrolled()) {
        showToast(tr("Enroll this Omarchy machine to comment on playlists"), QStringLiteral("info"));
        emit enrollmentRequiredForSharing();
        return;
    }
    const QString clean = body.trimmed();
    if (clean.size() < 2) {
        showToast(tr("Write at least 2 characters to post a comment"), QStringLiteral("info"));
        return;
    }
    const QString handle = m_enrolledEmail.section(QLatin1Char('@'), 0, 0);
    ensureSentinelAccessToken([this, idOrSlug, clean, handle](bool tokOk, const QString &token, const QString &tokErr) {
        if (!tokOk || token.isEmpty()) {
            showToast(tokErr.isEmpty() ? tr("Verify your machine enrollment to comment.") : tokErr,
                      QStringLiteral("error"));
            emit enrollmentRequiredForSharing();
            return;
        }
        m_playlistHub.postCommentAsync(
            idOrSlug, clean, handle, token, m_enrolledDeviceId, m_enrolledCreatorDid,
            [this, idOrSlug](bool ok, const QJsonObject &payload, const QString &err) {
                if (!ok) {
                    showToast(err.isEmpty() ? tr("Could not post comment") : err, QStringLiteral("error"));
                    return;
                }
                const QJsonObject cmt = payload.value(QStringLiteral("comment")).toObject();
                if (!cmt.isEmpty() && m_activeCommentsPlaylistId == idOrSlug)
                    m_communityComments.prepend(cmt.toVariantMap());
                const int total = payload.value(QStringLiteral("commentCount")).toInt();
                for (int i = 0; i < m_communityPlaylists.size(); ++i) {
                    QVariantMap row = m_communityPlaylists.at(i).toMap();
                    if (row.value(QStringLiteral("id")).toString() == idOrSlug
                        || row.value(QStringLiteral("slug")).toString() == idOrSlug) {
                        row.insert(QStringLiteral("commentCount"), total);
                        m_communityPlaylists[i] = row;
                        break;
                    }
                }
                emit communityHubChanged();
                showToast(tr("Comment posted"), QStringLiteral("success"));
            });
    });
}

void Backend::setLinkedPlaylistManager(LinkedPlaylistManager *mgr) {
    m_linkedPlaylists = mgr;
}

LinkedPlaylistManager *Backend::linkedPlaylistManager() const {
    return m_linkedPlaylists.data();
}

bool Backend::previewImportFromString(const QString &uriOrPath) {
    QString input = uriOrPath.trimmed();
    if (input.isEmpty())
        return false;

    if (input.startsWith(QStringLiteral("omarchy-rocks://"), Qt::CaseInsensitive)
        || input.startsWith(QStringLiteral("omarchyrocks://"), Qt::CaseInsensitive)) {
        const QUrl deepUrl(input);
        const QString hostLower = deepUrl.host().toLower();
        const QString pathStr = deepUrl.path();
        if (hostLower == QLatin1String("linked-playlist")
            || pathStr.startsWith(QLatin1String("/linked-playlist/"), Qt::CaseInsensitive)) {
            if (!m_linkedPlaylists) {
                showToast(tr("Linked playlists unavailable"), QStringLiteral("error"));
                return false;
            }
            QString cleanPath = pathStr;
            if (cleanPath.startsWith(QLatin1String("/linked-playlist/"), Qt::CaseInsensitive))
                cleanPath = cleanPath.mid(17);
            while (cleanPath.startsWith(QLatin1Char('/')))
                cleanPath = cleanPath.mid(1);
            const QString playlistId = cleanPath.section(QLatin1Char('/'), 0, 0).trimmed();
            const QUrlQuery q(deepUrl);
            QString bundleId = q.queryItemValue(QStringLiteral("bundle")).trimmed();
            if (bundleId.isEmpty())
                bundleId = q.queryItemValue(QStringLiteral("manifest_bundle_id")).trimmed();
            if (bundleId.isEmpty())
                bundleId = QStringLiteral("vb_pending_sync");
            QString domainId = q.queryItemValue(QStringLiteral("domain")).trimmed();
            if (domainId.isEmpty())
                domainId = q.queryItemValue(QStringLiteral("domain_id")).trimmed();
            QString grantUrl = q.queryItemValue(QStringLiteral("grant")).trimmed();
            if (grantUrl.isEmpty())
                grantUrl = q.queryItemValue(QStringLiteral("grant_url")).trimmed();
            const QVariantMap res = m_linkedPlaylists->acceptLinkedPlaylist(playlistId, bundleId, domainId, grantUrl);
            const bool ok = res.value(QStringLiteral("ok")).toBool();
            if (ok) {
                showToast(tr("Linked playlist accepted (Metadata Only): %1").arg(playlistId), QStringLiteral("success"));
            } else {
                showToast(tr("Linked playlist link rejected: %1").arg(res.value(QStringLiteral("error")).toString()),
                          QStringLiteral("error"));
            }
            return ok;
        }
    }

    PlaylistDecodeResult decoded;
    QString sourceSummary;

    if (input.startsWith(QStringLiteral("omarchy-rocks://"), Qt::CaseInsensitive)
        || input.startsWith(QStringLiteral("omarchyrocks://"), Qt::CaseInsensitive)
        || input.startsWith(QStringLiteral("omarchytv://"), Qt::CaseInsensitive)
        || input.startsWith(QStringLiteral("aimvc://"), Qt::CaseInsensitive)) {
        decoded = PlaylistCodec::decodeShareUri(input);
        sourceSummary = QStringLiteral("Omarchy Rocks share link");
    } else {
        QString localPath = input;
        if (localPath.startsWith(QStringLiteral("file://"), Qt::CaseInsensitive))
            localPath = QUrl(localPath).toLocalFile();
        const QFileInfo fi(localPath);
        if (!fi.exists() || !fi.isFile()) {
            showToast(tr("Paste an omarchy-rocks:// or aimvc:// share link or drop a .m3u8 / .aimvc.json file"),
                      QStringLiteral("error"));
            return false;
        }
        sourceSummary = fi.fileName();
        const QString ext = fi.suffix().toLower();
        if (ext == QStringLiteral("json")) {
            QFile f(localPath);
            if (f.open(QIODevice::ReadOnly))
                decoded = PlaylistCodec::fromBundleJson(f.read(2 * 1024 * 1024), /*allowLocalFiles=*/true);
        } else if (ext == QStringLiteral("m3u") || ext == QStringLiteral("m3u8")) {
            QFile f(localPath);
            if (f.open(QIODevice::ReadOnly))
                decoded = PlaylistCodec::fromExtendedM3u8(QString::fromUtf8(f.read(2 * 1024 * 1024)),
                                                          fi.completeBaseName(), /*allowLocalFiles=*/true);
        } else if (ext == QStringLiteral("mp4") || ext == QStringLiteral("mkv") || ext == QStringLiteral("webm")
                   || ext == QStringLiteral("mov") || ext == QStringLiteral("mp3") || ext == QStringLiteral("flac")) {
            MediaItem item;
            item.id = QStringLiteral("local-drop-") + fi.fileName();
            item.connector = QStringLiteral("local");
            item.title = fi.completeBaseName();
            item.creator = fi.dir().dirName();
            item.sourceUri = QUrl::fromLocalFile(fi.absoluteFilePath()).toString();
            item.playableUrl = item.sourceUri;
            SmartChannel sc;
            sc.title = fi.completeBaseName();
            sc.folder = QStringLiteral("Local");
            sc.connectors = {QStringLiteral("local")};
            sc.items = {item};
            decoded.ok = true;
            decoded.format = QStringLiteral("local");
            decoded.channel = sc;
            decoded.domains = {QStringLiteral("local-file")};
        } else {
            showToast(tr("Unsupported file format: .%1").arg(ext), QStringLiteral("error"));
            return false;
        }
    }

    if (!decoded.ok) {
        showToast(decoded.error.isEmpty() ? tr("Could not read playlist") : decoded.error, QStringLiteral("error"));
        return false;
    }

    m_pendingImportChannel = decoded.channel;
    m_hasPendingImport = true;

    QVariantList itemsList;
    for (const MediaItem &m : decoded.channel.items)
        itemsList.append(m.toVariantMap());

    m_pendingImport = QVariantMap{
        {QStringLiteral("valid"), true},
        {QStringLiteral("title"), decoded.channel.title},
        {QStringLiteral("folder"), decoded.channel.folder},
        {QStringLiteral("playMode"), decoded.channel.playMode},
        {QStringLiteral("format"), decoded.format},
        {QStringLiteral("sourceSummary"), sourceSummary},
        {QStringLiteral("itemCount"), static_cast<int>(decoded.channel.items.size())},
        {QStringLiteral("totalDurationLabel"), PlaylistCodec::formatTotalDuration(decoded.channel.totalDurationSec())},
        {QStringLiteral("domains"), decoded.domains},
        {QStringLiteral("items"), itemsList},
    };
    emit pendingImportChanged();
    emit importPreviewReady();
    return true;
}

QString Backend::confirmPendingImport(bool tuneNow) {
    if (!m_hasPendingImport)
        return {};
    SmartChannel sc = m_pendingImportChannel;
    m_hasPendingImport = false;
    m_pendingImport.clear();
    emit pendingImportChanged();

    const QString id = saveSmartChannel(sc);
    if (tuneNow && !id.isEmpty())
        tuneChannelById(id, false);
    return id;
}

void Backend::cancelPendingImport() {
    if (!m_hasPendingImport)
        return;
    m_hasPendingImport = false;
    m_pendingImport.clear();
    emit pendingImportChanged();
}

void Backend::clearMediaTelemetry() {
    const bool hadAny = !m_videoResolution.isEmpty() || !m_videoCodec.isEmpty()
                        || !m_audioCodec.isEmpty() || m_bufferProgress > 0.0;
    m_videoResolution.clear();
    m_videoCodec.clear();
    m_audioCodec.clear();
    m_bufferProgress = 0.0;
    if (hadAny)
        emit telemetryChanged();
}

bool Backend::currentIsPrivateVaultStream() const {
    if (VaultStreamProxy::isVaultProxyUrl(m_activeStreamUrl)
        || VaultStreamProxy::isVaultProxyUrl(m_localPlaybackUrl)) {
        return true;
    }
    const QString chId = currentChannelId();
    if (chId == QLatin1String("smart-local-omarchy-vault") || chId.startsWith(QLatin1String("smart-linked-")))
        return true;
    if (m_activeStreamUrl.isLocalFile()) {
        const QString envRoot = qEnvironmentVariable("OMARCHY_VAULT_ROOT").trimmed();
        const QString vaultRoot = envRoot.isEmpty() ? (QDir::homePath() + QStringLiteral("/Media/omarchy-vault")) : envRoot;
        const QString incomingDir = QFileInfo(vaultRoot + QStringLiteral("/incoming")).canonicalFilePath();
        const QString canonFile = QFileInfo(m_activeStreamUrl.toLocalFile()).canonicalFilePath();
        if (!incomingDir.isEmpty() && !canonFile.isEmpty() && canonFile.startsWith(incomingDir + QLatin1Char('/')))
            return true;
    }
    return false;
}

bool Backend::playVaultStream(const VaultStreamProxy::StreamSpec &spec, const QString &title,
                              const QString &subtitle) {
    const QUrl proxyUrl = m_vaultStreamProxy.registerStream(spec);
    if (!proxyUrl.isValid() || proxyUrl.isEmpty())
        return false;

    ++m_requestGen;
    m_sessionRefreshTimer.stop();
    m_currentIndex = -1;
    m_adHocTitle = title.trimmed().isEmpty() ? QStringLiteral("Private Vault Stream") : title.trimmed();
    m_adHocSubtitle = subtitle.trimmed();
    m_playbackRequested = true;
    m_loading = false;
    m_errorText.clear();
    clearMediaTelemetry();

    if (!m_activeVaultSlotId.isEmpty() && m_activeVaultSlotId != spec.slotId.trimmed())
        m_vaultStreamProxy.clearSlot(m_activeVaultSlotId);
    m_activeVaultSlotId = spec.slotId.trimmed();

    setActiveStreamUrl(proxyUrl, /*useLiveEdgeProxy=*/false);
    emit currentChannelChanged();
    emit smartTrackChanged();
    emit statusChanged();
    return true;
}

void Backend::setActiveStreamUrl(const QUrl &url, bool useLiveEdgeProxy, bool silentRefresh) {
    if (!VaultStreamProxy::isVaultProxyUrl(url) && !m_activeVaultSlotId.isEmpty()) {
        m_vaultStreamProxy.clearSlot(m_activeVaultSlotId);
        m_activeVaultSlotId.clear();
    }
    const bool activeChanged = (m_activeStreamUrl != url);
    m_activeStreamUrl = url;

    QUrl nextLocal = url;
    if (url.isEmpty()) {
        if (!m_activeProxySlotId.isEmpty()) {
            m_hlsProxy.clearSlot(m_activeProxySlotId);
            m_activeProxySlotId.clear();
        }
        nextLocal = QUrl();
    } else if (useLiveEdgeProxy && HlsLiveEdgeProxy::isLikelyHlsUrl(url)) {
        // On silent Partner Door session rotation, reuse the existing proxy slot so
        // FFmpeg picks up the rotated `sid` seamlessly on its next playlist reload
        // with zero MediaPlayer source teardown or rebuffer hiccup.
        const QString slotId = (silentRefresh && !m_activeProxySlotId.isEmpty())
                                   ? m_activeProxySlotId
                                   : QStringLiteral("g%1").arg(m_requestGen);
        if (!m_activeProxySlotId.isEmpty() && m_activeProxySlotId != slotId)
            m_hlsProxy.clearSlot(m_activeProxySlotId);
        m_activeProxySlotId = slotId;
        const QUrl originUrl(mvcOrigin());
        const bool isDevLoopback =
            originUrl.isValid()
            && (originUrl.host() == QLatin1String("127.0.0.1") || originUrl.host() == QLatin1String("localhost"))
            && url.host() == originUrl.host() && url.port() == originUrl.port();
        nextLocal = m_hlsProxy.registerStream(slotId, url, isDevLoopback);
    } else if (!m_activeProxySlotId.isEmpty()) {
        m_hlsProxy.clearSlot(m_activeProxySlotId);
        m_activeProxySlotId.clear();
    }

    const bool localChanged = (m_localPlaybackUrl != nextLocal);
    m_localPlaybackUrl = nextLocal;

    if (activeChanged || !silentRefresh)
        emit streamChanged();
    if (localChanged)
        emit localPlaybackUrlChanged();
}

void Backend::playAdHocMediaItem(const MediaItem &item) {
    const int gen = ++m_requestGen;
    m_sessionRefreshTimer.stop();
    m_currentIndex = -1;
    m_adHocTitle = item.title;
    m_adHocSubtitle = item.creator;
    m_playbackRequested = true;
    setActiveStreamUrl(QUrl());
    nextPreroll(QStringLiteral("connecting"));
    // Unified single-Home-page experience: channels start right inside the Home page player
    // floating over the full-screen Astronaut background (unless already in fullscreen/compact).
    m_errorText.clear();
    clearMediaTelemetry();
    emit currentChannelChanged();
    emit smartTrackChanged();
    resolveAndPlayItem(item, gen, QStringLiteral("Bezz · ") + item.connector.toUpper());
}

void Backend::rebuildChannels() {
    const QString previousId = currentChannelId();
    m_channels.clear();

    if (m_mvcEnabled) {
        const QList<OcmeChannel> &dirChannels = m_ocmeClient.snapshot().channels;
        for (const OcmeChannel &oc : dirChannels) {
            if (oc.directoryVisibility == QStringLiteral("hidden"))
                continue;
            const QString localId = oc.canonicalLocalChannelId();
            ChannelEntry entry;
            entry.id = localId;
            entry.title = oc.name;
            entry.subtitle = oc.tagline + QStringLiteral(" · ") + oc.displayDomain();
            entry.category = QStringLiteral("OCME Network");
            entry.kind = (localId == QStringLiteral("mvc-live")) ? QStringLiteral("mvc") : QStringLiteral("ocme");
            entry.url = oc.hlsMasterUrl;
            entry.channelNumber = oc.channelNumber;
            entry.displayNumber = oc.displayNumber;
            entry.slug = oc.slug;
            entry.tagline = oc.tagline;
            entry.accentColor = oc.branding.accentColor;
            entry.logoUrl = oc.branding.logoUrl;
            entry.posterUrl = oc.branding.posterUrl;
            entry.thumbnailUrl = !oc.branding.posterUrl.isEmpty() ? oc.branding.posterUrl : oc.branding.logoUrl;
            entry.publicOrigin = oc.publicOrigin;
            entry.tvGuideUrl = oc.tvGuideUrl;
            entry.directoryVisibility = oc.directoryVisibility;
            entry.playable = oc.isPlayable();
            entry.featured = oc.isFeatured || oc.branding.isFeatured;
            entry.featuredRank = oc.featuredRank;
            entry.featuredBadge = oc.featuredBadge;
            entry.live = entry.playable;
            entry.badge = entry.playable ? QStringLiteral("LIVE") : QStringLiteral("STANDBY");
            entry.favorite = m_favorites.contains(entry.id);

            if (const OcmeChannelLiveState *st = m_guidePoller.liveState(entry.id)) {
                entry.channelMode = st->channelMode;
                const bool isLiveNow = st->isLive && st->channelMode != QStringLiteral("test") && entry.playable;
                entry.live = isLiveNow;
                entry.badge = isLiveNow ? QStringLiteral("LIVE")
                                        : (entry.directoryVisibility == QStringLiteral("coming_soon")
                                               ? QStringLiteral("SOON")
                                               : QStringLiteral("STANDBY"));
                entry.liveShowTitle = st->liveShowTitle;
                entry.liveTrackTitle = st->liveTrackTitle;
                entry.liveProgress = st->liveProgress;
                entry.nextSlotTitle = st->nextSlotTitle;
                entry.nextSlotTime = st->nextSlotTime;
                if (!st->thumbnailUrl.isEmpty())
                    entry.thumbnailUrl = st->thumbnailUrl;
                entry.showrunnerName = st->showrunner.valid ? st->showrunner.name : QString();
                entry.showrunnerUrl = st->showrunner.valid ? st->showrunner.url : QString();
                entry.showrunnerDomain = st->showrunner.valid ? st->showrunner.domain : QString();
                for (const auto &cr : st->creators)
                    entry.creators.append(cr.toVariantMap());
                entry.goLiveActive = st->goLive.active;
                entry.goLiveTitle = st->goLive.showTitle;
                entry.goLiveHost = st->goLive.hostName;
            }
            m_channels.append(entry);
        }
    }

    for (const SmartChannel &sc : m_smartChannels) {
        ChannelEntry entry;
        entry.id = sc.id;
        entry.title = sc.title;
        entry.subtitle = sc.subtitle.isEmpty()
                             ? QStringLiteral("Smart Playlist · %1 items").arg(sc.items.size())
                             : sc.subtitle;
        entry.category = sc.folder.isEmpty() ? QStringLiteral("Smart Channel") : sc.folder;
        const bool isLocalChannel =
            sc.id.startsWith(QStringLiteral("smart-local-"))
            || (sc.connectors.size() == 1 && sc.connectors.first() == QStringLiteral("local"));
        entry.badge = isLocalChannel ? QStringLiteral("LOCAL") : QStringLiteral("BEZZ");
        if (!sc.items.isEmpty() && !sc.items.first().thumbnailUrl.isEmpty())
            entry.logoUrl = sc.items.first().thumbnailUrl;
        entry.kind = QStringLiteral("smart");
        entry.live = false;
        entry.favorite = m_favorites.contains(sc.id);
        m_channels.append(entry);
    }

    for (ChannelEntry c : m_m3uChannels) {
        c.favorite = m_favorites.contains(c.id);
        m_channels.append(c);
    }

    ChannelEntry bbb;
    bbb.id = QStringLiteral("open-bbb");
    bbb.title = QStringLiteral("Big Buck Bunny");
    bbb.subtitle = QStringLiteral("Blender Foundation · CC-BY");
    bbb.category = QStringLiteral("Open Cinema");
    bbb.badge = QStringLiteral("OPEN");
    bbb.url = QStringLiteral("https://archive.org/download/BigBuckBunny_124/Content/big_buck_bunny_720p_surround.mp4");
    bbb.kind = QStringLiteral("open");
    bbb.live = false;
    bbb.favorite = m_favorites.contains(bbb.id);
    m_channels.append(bbb);

    ChannelEntry tos;
    tos.id = QStringLiteral("open-tos");
    tos.title = QStringLiteral("Tears of Steel");
    tos.subtitle = QStringLiteral("Blender Foundation · CC-BY");
    tos.category = QStringLiteral("Open Cinema");
    tos.badge = QStringLiteral("OPEN");
    tos.url = QStringLiteral("https://download.blender.org/demo/movies/ToS/tears_of_steel_720p.mov");
    tos.kind = QStringLiteral("open");
    tos.live = false;
    tos.favorite = m_favorites.contains(tos.id);
    m_channels.append(tos);

    m_channelModel.setChannels(m_channels);

    int newIndex = -1;
    if (!previousId.isEmpty()) {
        for (int i = 0; i < m_channels.size(); ++i) {
            if (m_channels.at(i).id == previousId) {
                newIndex = i;
                break;
            }
        }
    }
    if (newIndex != m_currentIndex) {
        m_currentIndex = newIndex;
        emit currentChannelChanged();
    }
    emit channelsChanged();
}

void Backend::tuneChannel(int index, bool fromAgent) {
    if (index < 0 || index >= m_channels.size())
        return;

    if (!fromAgent)
        emit operatorManualAction();

    m_sessionRefreshTimer.stop();
    m_currentIndex = index;
    m_adHocTitle.clear();
    m_adHocSubtitle.clear();
    m_playbackRequested = true;
    m_mvcRetryCount = 0;
    if (!m_activeStreamUrl.isEmpty() || !m_localPlaybackUrl.isEmpty())
        setActiveStreamUrl(QUrl());
    nextPreroll(QStringLiteral("connecting"));
    // Unified single-Home-page experience: channels start right inside the Home page player
    // floating over the full-screen Astronaut background (unless already in fullscreen/compact).
    m_errorText.clear();
    clearMediaTelemetry();
    emit currentChannelChanged();
    emit smartTrackChanged();

    const ChannelEntry ch = m_channels.at(index);
    if ((ch.kind == QStringLiteral("ocme") || ch.kind == QStringLiteral("mvc"))
        && (!ch.playable || ch.channelMode == QStringLiteral("test"))) {
        m_loading = false;
        m_playbackRequested = false;
        showToast(tr("%1 is currently on standby").arg(ch.title), QStringLiteral("info"));
        emit statusChanged();
        return;
    }
    if (ch.kind == QStringLiteral("mvc")) {
        m_guidePoller.setActiveChannel(ch.id);
        syncActiveChannelGuideFromPoller();
        bootstrapMvcSession(index, false, false);
        QTimer::singleShot(350, this, [this, id = ch.id] { warmAdjacentOcmeChannels(id); });
        return;
    }
    if (ch.kind == QStringLiteral("ocme")) {
        ++m_requestGen;
        m_guidePoller.setActiveChannel(ch.id);
        syncActiveChannelGuideFromPoller();
        m_loading = false;
        m_statusText = ch.title;
        m_sessionOriginActive = QUrl(ch.publicOrigin).host();
        m_sessionMode = QStringLiteral("OCME Broadcast · Live Edge HLS");
        const QString safeHls = OcmeDirectoryClient::normalizeHttpsUrl(ch.url);
        if (safeHls.isEmpty()) {
            m_errorText = tr("Invalid broadcast stream URL");
            emit statusChanged();
            return;
        }
        setActiveStreamUrl(QUrl(safeHls), /*useLiveEdgeProxy=*/true);
        emit statusChanged();
        emit telemetryChanged();
        QTimer::singleShot(350, this, [this, id = ch.id] { warmAdjacentOcmeChannels(id); });
        return;
    }
    if (ch.kind == QStringLiteral("smart")) {
        m_smartRetryCount = 0;
        m_smartConsecutiveSkips = 0;
        tuneSmartChannelIndex(index);
        return;
    }

    ++m_requestGen;
    m_loading = false;
    m_statusText = ch.title;
    m_sessionOriginActive = QUrl(ch.url).host();
    m_sessionMode = ch.kind == QStringLiteral("m3u") ? QStringLiteral("M3U / HLS") : QStringLiteral("Direct MP4/MOV");
    const QUrl directUrl(ch.url);
    const bool useLiveEdge = ch.live || ch.kind == QStringLiteral("m3u");
    setActiveStreamUrl(directUrl, useLiveEdge);
    emit statusChanged();
    emit telemetryChanged();
}

bool Backend::tuneChannelById(const QString &channelId, bool fromAgent) {
    const QString target = channelId.trimmed();
    if (target.isEmpty())
        return false;
    QString resolvedId = target;
    if (const OcmeChannel *oc = m_ocmeClient.findByLocalId(target))
        resolvedId = oc->canonicalLocalChannelId();
    for (int i = 0; i < m_channels.size(); ++i) {
        const ChannelEntry &c = m_channels.at(i);
        if (c.id == resolvedId || c.id == target
            || (!c.displayNumber.isEmpty() && c.displayNumber.compare(target, Qt::CaseInsensitive) == 0)) {
            if (!c.playable || c.channelMode == QStringLiteral("test"))
                return false;
            tuneChannel(i, fromAgent);
            return true;
        }
    }
    return false;
}

void Backend::tuneSkinDefault(const QString &channelId, const QString &itemId,
                              const QString &fallbackTitle, const QString &fallbackCreator,
                              const QString &fallbackSourceUri, const QString &fallbackConnector,
                              int fallbackDurationSec, bool isAutoLaunch) {
    const QString targetCh = channelId.trimmed();
    const QString targetItem = itemId.trimmed();

    // Never "cork" first launch with a login wall: if auto-tuning on startup would hit the
    // optional Sentinel-gated AI Music Video Channel before the user has enrolled, silently
    // start an open/account-free playlist instead (or stay peacefully on Home).
    if (isAutoLaunch && targetCh == QStringLiteral("mvc-live") && !enrolled()) {
        if (!m_smartChannels.isEmpty()) {
            tuneChannelById(m_smartChannels.constFirst().id, false);
        }
        return;
    }

    if (!targetCh.isEmpty()) {
        if (!targetItem.isEmpty()) {
            if (SmartChannel *sc = findSmartChannelMut(targetCh)) {
                for (int i = 0; i < sc->items.size(); ++i) {
                    if (sc->items.at(i).id == targetItem) {
                        sc->cursor = i;
                        saveSmartChannels();
                        break;
                    }
                }
            }
        }
        if (tuneChannelById(targetCh, false))
            return;
    }

    if (!fallbackSourceUri.trimmed().isEmpty()) {
        MediaItem item;
        item.id = targetItem.isEmpty() ? QStringLiteral("skin-default") : targetItem;
        item.title = fallbackTitle.trimmed().isEmpty() ? QStringLiteral("Featured Video") : fallbackTitle.trimmed();
        item.creator = fallbackCreator.trimmed();
        item.sourceUri = fallbackSourceUri.trimmed();
        item.connector = fallbackConnector.trimmed().isEmpty() ? QStringLiteral("youtube") : fallbackConnector.trimmed();
        item.durationSec = qMax(0, fallbackDurationSec);
        playAdHocMediaItem(item);
        return;
    }

    if (!m_channels.isEmpty())
        tuneChannel(0, false);
}

void Backend::tuneSmartChannelIndex(int targetIndex) {
    if (targetIndex < 0 || targetIndex >= m_channels.size())
        return;
    const QString id = m_channels.at(targetIndex).id;
    MediaItem item;
    SmartChannel scSnapshot;
    bool found = false;
    for (SmartChannel &sc : m_smartChannels) {
        if (sc.id != id)
            continue;
        if (sc.items.isEmpty()) {
            m_loading = false;
            setActiveStreamUrl(QUrl());
            m_errorText = tr("Playlist has no playable items yet — double-click to edit or expand with Bezz");
            emit statusChanged();
            return;
        }
        sc.cursor = qBound(0, sc.cursor, static_cast<int>(sc.items.size()) - 1);
        item = sc.items.at(sc.cursor);
        scSnapshot = sc;
        found = true;
        break;
    }
    if (!found)
        return;

    const int gen = ++m_requestGen;
    emit smartTrackChanged();
    resolveAndPlayItem(item, gen, QStringLiteral("Bezz Smart · ") + item.connector.toUpper());
    if (gen == m_requestGen)
        prefetchNextSmartItem(scSnapshot);
}

void Backend::resolveAndPlayItem(const MediaItem &item, int gen, const QString &sessionLabel) {
    m_loading = true;
    m_errorText.clear();
    clearMediaTelemetry();
    m_activeSmartSourceUri = item.sourceUri;
    m_statusText = m_smartRetryCount > 0 ? tr("Retrying %1...").arg(item.title) : tr("Resolving %1...").arg(item.title);
    m_sessionOriginActive = QUrl(item.sourceUri).host();
    m_sessionMode = sessionLabel;
    emit statusChanged();
    emit telemetryChanged();
    emit streamChanged();

    QPointer<Backend> self(this);
    using ResolveStatus = ConnectorManager::ResolveStatus;
    m_connectors.resolvePlaybackAsync(item, [self, gen, item](ResolveStatus status, const QUrl &url, const QString &err) {
        if (!self || gen != self->m_requestGen)
            return;
        if (status != ResolveStatus::Ready || !url.isValid()) {
            const QString reason = err.isEmpty() ? self->tr("Could not resolve media stream") : err;
            if (status != ResolveStatus::PolicyBlocked && self->tryRecoverSmartTrack(reason))
                return;
            self->m_loading = false;
            self->m_errorText = reason;
            emit self->statusChanged();
            return;
        }
        self->m_loading = false;
        self->m_errorText.clear();
        self->m_statusText = item.title;
        self->setActiveStreamUrl(url, item.live);
        self->recordWatchHistory(item.id);
        emit self->statusChanged();
    });
}

bool Backend::tryRecoverSmartTrack(const QString &reason) {
    if (!currentIsSmart())
        return false;
    // Never retry or advance the playlist cursor when a required local helper (e.g. yt-dlp) is missing.
    if (reason.contains(QStringLiteral("yt-dlp"), Qt::CaseInsensitive)
        && (reason.contains(QStringLiteral("not found"), Qt::CaseInsensitive)
            || reason.contains(QStringLiteral("not installed"), Qt::CaseInsensitive)
            || reason.contains(QStringLiteral("install"), Qt::CaseInsensitive))) {
        return false;
    }
    SmartChannel *sc = findSmartChannelMut(currentChannelId());
    if (!sc || sc->items.isEmpty())
        return false;

    const int n = static_cast<int>(sc->items.size());
    sc->cursor = qBound(0, sc->cursor, n - 1);
    const MediaItem failedItem = sc->items.at(sc->cursor);

    // Always bust any stale cached stream URL on failure.
    m_connectors.invalidateCachedUrl(failedItem.sourceUri);

    // 1. Retry once with a fresh resolution in case the cached signed URL expired.
    if (m_smartRetryCount < 1) {
        ++m_smartRetryCount;
        const int gen = ++m_requestGen;
        setActiveStreamUrl(QUrl());
        resolveAndPlayItem(failedItem, gen, QStringLiteral("Bezz Smart · ") + failedItem.connector.toUpper());
        return true;
    }

    // 2. Auto-skip over dead/geo-blocked tracks (bounded so we never spin forever).
    const int maxSkips = qMin(n - 1, 4);
    if (n > 1 && m_smartConsecutiveSkips < maxSkips) {
        ++m_smartConsecutiveSkips;
        m_smartRetryCount = 0;
        sc->cursor = (sc->cursor + 1) % n;
        saveSmartChannels();
        setActiveStreamUrl(QUrl());
        showToast(tr("Skipped unavailable track: %1").arg(failedItem.title), QStringLiteral("info"));
        tuneSmartChannelIndex(m_currentIndex);
        return true;
    }

    Q_UNUSED(reason);
    return false;
}

void Backend::prefetchNextSmartItem(const SmartChannel &sc) {
    const int n = static_cast<int>(sc.items.size());
    if (n < 2)
        return;
    const int cur = qBound(0, sc.cursor, n - 1);
    const int nextIdx = (cur + 1) % n;
    const MediaItem &nextItem = sc.items.at(nextIdx);
    if (!m_connectors.hasWarmUrl(nextItem.sourceUri)) {
        m_connectors.resolvePlayableUrlAsync(
            nextItem, [](bool, const QUrl &, const QString &) {}, ConnectorManager::ResolvePriority::Background);
    }
    if (n >= 3) {
        const int prevIdx = (cur - 1 + n) % n;
        const MediaItem &prevItem = sc.items.at(prevIdx);
        if (prevIdx != nextIdx && !m_connectors.hasWarmUrl(prevItem.sourceUri)) {
            m_connectors.resolvePlayableUrlAsync(
                prevItem, [](bool, const QUrl &, const QString &) {}, ConnectorManager::ResolvePriority::Background);
        }
    }
}

void Backend::warmChannel(const QString &channelId) {
    const QString key = channelId.trimmed();
    if (key.isEmpty())
        return;
    if (const OcmeChannel *oc = m_ocmeClient.findByLocalId(key)) {
        if (oc->isPlayable() && !oc->hlsMasterUrl.isEmpty()) {
            const QString localId = oc->canonicalLocalChannelId();
            const OcmeChannelLiveState *st = m_guidePoller.liveState(localId);
            // Only pre-warm once now-playing confirms channel is live and not in test mode.
            if (st && st->isLive && st->channelMode != QStringLiteral("test"))
                m_hlsProxy.warmStream(QStringLiteral("warm-") + localId, QUrl(oc->hlsMasterUrl));
        }
        return;
    }
    const SmartChannel *sc = findSmartChannel(key);
    if (!sc || sc->items.isEmpty())
        return;
    const int cur = qBound(0, sc->cursor, static_cast<int>(sc->items.size()) - 1);
    const MediaItem &curItem = sc->items.at(cur);
    if (!m_connectors.hasWarmUrl(curItem.sourceUri)) {
        m_connectors.resolvePlayableUrlAsync(
            curItem, [](bool, const QUrl &, const QString &) {}, ConnectorManager::ResolvePriority::Background);
    }
}

void Backend::warmAdjacentOcmeChannels(const QString &activeChannelId) {
    QList<QString> playableOcme;
    for (const ChannelEntry &c : m_channels) {
        if ((c.kind == QStringLiteral("mvc") || c.kind == QStringLiteral("ocme")) && c.playable
            && c.channelMode != QStringLiteral("test")) {
            playableOcme.append(c.id);
        }
    }
    const int idx = playableOcme.indexOf(activeChannelId);
    if (idx < 0 || playableOcme.size() < 2)
        return;
    const QString nextId = playableOcme.at((idx + 1) % playableOcme.size());
    warmChannel(nextId);
    if (playableOcme.size() >= 3) {
        const QString prevId = playableOcme.at((idx - 1 + playableOcme.size()) % playableOcme.size());
        if (prevId != nextId)
            warmChannel(prevId);
    }
}

void Backend::warmFeaturedPlaylists() {
    QList<const SmartChannel *> candidates;
    for (const SmartChannel &sc : m_smartChannels) {
        if (sc.items.isEmpty())
            continue;
        if (sc.featured)
            candidates.append(&sc);
    }
    std::sort(candidates.begin(), candidates.end(), [](const SmartChannel *a, const SmartChannel *b) {
        const int ra = a->featuredRank > 0 ? a->featuredRank : 9999;
        const int rb = b->featuredRank > 0 ? b->featuredRank : 9999;
        return ra < rb;
    });
    for (const SmartChannel &sc : m_smartChannels) {
        if (candidates.size() >= 4)
            break;
        if (sc.items.isEmpty() || sc.featured)
            continue;
        if (sc.connectors.size() == 1 && sc.connectors.constFirst() == QStringLiteral("local"))
            continue;
        candidates.append(&sc);
    }

    int staggerIdx = 0;
    for (const SmartChannel *sc : candidates) {
        if (staggerIdx >= 4)
            break;
        const QString id = sc->id;
        const int cur = qBound(0, sc->cursor, static_cast<int>(sc->items.size()) - 1);
        if (m_connectors.hasWarmUrl(sc->items.at(cur).sourceUri))
            continue;
        const int delayMs = staggerIdx * 350;
        ++staggerIdx;
        if (delayMs == 0) {
            warmChannel(id);
        } else {
            QTimer::singleShot(delayMs, this, [this, id] { warmChannel(id); });
        }
    }
}

void Backend::skipSmartTrack() {
    if (!currentIsSmart())
        return;
    m_smartRetryCount = 0;
    m_smartConsecutiveSkips = 0;
    const QString id = currentChannelId();
    QString nextTitle;
    bool updated = false;
    for (SmartChannel &sc : m_smartChannels) {
        if (sc.id == id && !sc.items.isEmpty()) {
            const int n = static_cast<int>(sc.items.size());
            if (sc.playMode == QStringLiteral("shuffle") && n > 1) {
                int pick = QRandomGenerator::global()->bounded(n - 1);
                if (pick >= sc.cursor)
                    ++pick;
                sc.cursor = pick;
            } else {
                sc.cursor = (sc.cursor + 1) % n;
            }
            nextTitle = sc.items.at(sc.cursor).title;
            updated = true;
            break;
        }
    }
    if (!updated)
        return;
    saveSmartChannels();
    if (!m_activeStreamUrl.isEmpty() || !m_localPlaybackUrl.isEmpty())
        setActiveStreamUrl(QUrl());
    tuneSmartChannelIndex(m_currentIndex);
    showToast(tr("Up next: %1").arg(nextTitle));
}

void Backend::previousSmartTrack() {
    if (!currentIsSmart())
        return;
    m_smartRetryCount = 0;
    m_smartConsecutiveSkips = 0;
    const QString id = currentChannelId();
    bool updated = false;
    for (SmartChannel &sc : m_smartChannels) {
        if (sc.id == id && !sc.items.isEmpty()) {
            sc.cursor = sc.cursor <= 0 ? static_cast<int>(sc.items.size()) - 1 : sc.cursor - 1;
            updated = true;
            break;
        }
    }
    if (!updated)
        return;
    saveSmartChannels();
    if (!m_activeStreamUrl.isEmpty() || !m_localPlaybackUrl.isEmpty())
        setActiveStreamUrl(QUrl());
    tuneSmartChannelIndex(m_currentIndex);
}

void Backend::handleMediaEnded() {
    if (!currentIsSmart())
        return;
    const SmartChannel *sc = findSmartChannel(currentChannelId());
    if (sc && sc->playMode == QStringLiteral("loop") && !sc->items.isEmpty()) {
        if (!m_activeStreamUrl.isEmpty() || !m_localPlaybackUrl.isEmpty())
            setActiveStreamUrl(QUrl());
        tuneSmartChannelIndex(m_currentIndex);
        return;
    }
    skipSmartTrack();
}

void Backend::toggleFavorite(const QString &channelId) {
    const QString id = channelId.trimmed();
    if (id.isEmpty())
        return;
    setFavorite(id, !m_favorites.contains(id));
}

bool Backend::setFavorite(const QString &channelId, bool favorite) {
    const QString id = channelId.trimmed();
    if (id.isEmpty())
        return false;
    const bool already = m_favorites.contains(id);
    if (already == favorite)
        return true;
    if (favorite)
        m_favorites.insert(id);
    else
        m_favorites.remove(id);
    for (ChannelEntry &c : m_channels) {
        if (c.id == id)
            c.favorite = favorite;
    }
    m_channelModel.setFavorites(m_favorites);
    saveConfig();
    emit favoritesChanged();
    emit channelsChanged();
    if (id == currentChannelId())
        emit currentChannelChanged();
    showToast(favorite ? tr("Added to favorites") : tr("Removed from favorites"));
    return true;
}

bool Backend::isFavorite(const QString &channelId) const {
    return m_favorites.contains(channelId);
}

void Backend::nextChannel() {
    if (m_channels.isEmpty())
        return;
    const int next = (m_currentIndex + 1) % static_cast<int>(m_channels.size());
    tuneChannel(next);
}

void Backend::previousChannel() {
    if (m_channels.isEmpty())
        return;
    const int prev = m_currentIndex <= 0 ? static_cast<int>(m_channels.size()) - 1 : m_currentIndex - 1;
    tuneChannel(prev);
}

void Backend::reloadCurrent() {
    if (m_currentIndex >= 0 && m_currentIndex < m_channels.size()) {
        if (!m_activeSmartSourceUri.isEmpty())
            m_connectors.invalidateCachedUrl(m_activeSmartSourceUri);
        showToast(tr("Reloading stream..."));
        tuneChannel(m_currentIndex);
    }
}

void Backend::setHomeMode(bool on) {
    if (m_homeMode == on)
        return;
    m_homeMode = on;
    emit homeModeChanged();
}

void Backend::stopPlayback() {
    ++m_requestGen;
    m_sessionRefreshTimer.stop();
    m_playbackRequested = false;
    m_loading = false;
    m_playing = false;
    m_buffering = false;
    m_mainVideoReady = false;
    m_mediaPositionMs = 0;
    m_mediaDurationMs = 0;
    m_mediaSeekable = false;
    setActiveStreamUrl(QUrl());
    m_statusText.clear();
    m_errorText.clear();
    m_mvcRetryCount = 0;
    m_smartRetryCount = 0;
    m_smartConsecutiveSkips = 0;
    setHomeMode(true);
    emit playbackStateChanged();
    emit timelineChanged();
    emit statusChanged();
}

void Backend::returnHome() {
    // Keep the active stream alive so the video docks seamlessly into the
    // Lunar Cinema TV in front of the Astronaut on Home.
    setHomeMode(true);
}

void Backend::resumePlayer() {
    if (m_playbackRequested) {
        setHomeMode(false);
        return;
    }
    if (!m_channels.isEmpty())
        tuneChannel(m_currentIndex >= 0 ? m_currentIndex : 0);
}

void Backend::nextPreroll(const QString &mood) {
    if (m_preroll.isEmpty())
        m_preroll.reload();
    m_preroll.pickNext(mood);
    emit prerollChanged();
}

void Backend::reloadPrerollCatalog() {
    m_preroll.reload();
    emit prerollChanged();
}

void Backend::reportPlaybackError(const QString &detail) {
    nextPreroll(QStringLiteral("retry"));
    if (m_currentIndex >= 0 && m_currentIndex < m_channels.size()
        && m_channels.at(m_currentIndex).kind == QStringLiteral("mvc")
        && m_mvcRetryCount < kMaxMvcRetries) {
        ++m_mvcRetryCount;
        const int targetIdx = m_currentIndex;
        const int gen = m_requestGen;
        const qint64 waitMs = m_hasBootstrapped ? qMax<qint64>(0, kRebootstrapDebounceMs - m_lastBootstrapTimer.elapsed()) : 0;
        if (waitMs > 0) {
            m_loading = true;
            m_statusText = tr("Reconnecting...");
            emit statusChanged();
            QTimer::singleShot(static_cast<int>(waitMs), this, [this, targetIdx, gen] {
                if (gen == m_requestGen && targetIdx == m_currentIndex && m_playbackRequested)
                    bootstrapMvcSession(targetIdx, true, false);
            });
        } else {
            bootstrapMvcSession(targetIdx, true, false);
        }
        return;
    }
    if (tryRecoverSmartTrack(detail))
        return;
    m_loading = false;
    m_playing = false;
    m_buffering = false;
    m_errorText = detail.isEmpty() ? tr("Playback error") : detail;
    emit playbackStateChanged();
    emit statusChanged();
}

void Backend::updateMediaTelemetry(const QString &resolution, const QString &videoCodec,
                                   const QString &audioCodec, double bufferProgress) {
    bool changed = false;
    if (!resolution.isEmpty() && m_videoResolution != resolution) {
        m_videoResolution = resolution;
        changed = true;
    }
    if (!videoCodec.isEmpty() && m_videoCodec != videoCodec) {
        m_videoCodec = videoCodec;
        changed = true;
    }
    if (!audioCodec.isEmpty() && m_audioCodec != audioCodec) {
        m_audioCodec = audioCodec;
        changed = true;
    }
    const double clampedBuf = qBound(0.0, bufferProgress, 1.0);
    if (qAbs(m_bufferProgress - clampedBuf) > 0.01) {
        m_bufferProgress = clampedBuf;
        changed = true;
    }
    if (changed)
        emit telemetryChanged();
}

void Backend::bootstrapMvcSession(int targetIndex, bool isRetry, bool silentRefresh) {
    const int gen = silentRefresh ? m_requestGen : ++m_requestGen;
    m_hasBootstrapped = true;
    m_lastBootstrapTimer.restart();
    if (!silentRefresh) {
        m_loading = true;
        m_errorText.clear();
        m_statusText = isRetry ? tr("Refreshing session...") : tr("Connecting to channel...");
        emit statusChanged();
        emit streamChanged();
    }

    const QString origin = resolveOrigin(m_mvcOrigin);
    m_sessionOriginActive = origin;
    m_sessionMode = QStringLiteral("Partner Door · omarchy-linux");
    emit telemetryChanged();

    const QUrl endpoint(origin + QString::fromLatin1(kSessionPath));
    QNetworkRequest req(endpoint);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json; charset=utf-8"));
    req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUserAgent));
    req.setRawHeader("Accept", "application/json");
    req.setTransferTimeout(kRequestTimeoutMs);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);

    QJsonObject payload;
    payload.insert("tvId", m_tvId);
    payload.insert("platform", QStringLiteral("omarchy-linux"));
    payload.insert("appVersion", QString::fromLatin1(kAppVersion));

    if (!m_enrolledDeviceId.isEmpty() && m_deviceIdentity.isValid()) {
        const qint64 tsSec = QDateTime::currentSecsSinceEpoch();
        const QByteArray msg = QStringLiteral("AIMVC_SESSION_V1\n%1\n%2\nomarchy-linux")
                                   .arg(m_enrolledDeviceId)
                                   .arg(tsSec)
                                   .toUtf8();
        const QString sig = m_deviceIdentity.signBase64Url(msg);
        req.setRawHeader("X-AIMVC-Device-Id", m_enrolledDeviceId.toUtf8());
        req.setRawHeader("X-AIMVC-Timestamp", QByteArray::number(tsSec));
        req.setRawHeader("X-AIMVC-Signature", sig.toUtf8());
    }

    QNetworkReply *reply = m_network.post(req, QJsonDocument(payload).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, gen, targetIndex, silentRefresh] {
        reply->deleteLater();
        if (gen != m_requestGen || targetIndex != m_currentIndex)
            return;

        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray body = reply->readAll();
        if (httpStatus == 401 || httpStatus == 403) {
            const QJsonObject errObj = QJsonDocument::fromJson(body).object();
            const QString errCode = errObj.value(QStringLiteral("error")).toString();
            m_sessionRefreshTimer.stop();
            m_loading = false;
            m_playbackRequested = false;
            setActiveStreamUrl(QUrl());
            if (errCode == QStringLiteral("clock_skew")) {
                m_errorText = tr("System clock mismatch — enable NTP time sync and try again.");
                emit statusChanged();
                showToast(m_errorText, QStringLiteral("error"));
                return;
            }
            if (errCode == QStringLiteral("enrollment_required")
                || errCode == QStringLiteral("invalid_device_signature")) {
                if (!m_enrolledDeviceId.isEmpty()) {
                    m_enrolledDeviceId.clear();
                    m_enrolledEmail.clear();
                    m_enrolledCreatorDid.clear();
                    m_sentinelAccessToken.clear();
                    m_sentinelRefreshToken.clear();
                    saveEnrollment();
                    emit enrollmentChanged();
                }
                m_errorText.clear();
                setHomeMode(true);
                emit statusChanged();
                emit enrollmentRequired();
                return;
            }
            // Fail closed on any other 401/403 (never fall back to direct HLS).
            m_errorText = tr("Session refused (HTTP %1)").arg(httpStatus);
            emit statusChanged();
            return;
        }
        if (httpStatus == 503) {
            if (!silentRefresh) {
                m_loading = false;
                m_errorText = tr("AI Music Video Channel is temporarily paused for maintenance.");
                emit statusChanged();
            }
            return;
        }
        if (reply->error() != QNetworkReply::NoError || httpStatus < 200 || httpStatus >= 300) {
            if (silentRefresh) {
                // Retry background session rotation in 60s without disrupting active playback.
                m_sessionRefreshTimer.start(60000);
                return;
            }
            m_loading = false;
            m_errorText = httpStatus > 0 ? tr("Session refused (HTTP %1)").arg(httpStatus)
                                         : tr("Unable to reach channel server");
            emit statusChanged();
            return;
        }

        const SessionResult parsed = parseSessionResponse(body);
        if (!parsed.ok || parsed.streamUrl.isEmpty()) {
            if (silentRefresh) {
                m_sessionRefreshTimer.start(60000);
                return;
            }
            m_loading = false;
            m_errorText = parsed.error.isEmpty() ? tr("Invalid stream session") : parsed.error;
            emit statusChanged();
            return;
        }

        m_loading = false;
        m_errorText.clear();
        m_statusText = parsed.channelName;
        setActiveStreamUrl(QUrl(parsed.streamUrl), /*useLiveEdgeProxy=*/true, silentRefresh);
        if (parsed.refreshAfterSec >= 60) {
            const int delaySec = qBound(60, parsed.refreshAfterSec, 43200);
            m_sessionRefreshTimer.start(delaySec * 1000);
        }
        if (!silentRefresh)
            emit statusChanged();
    });
}

void Backend::loadEnrollment() {
    const QString path = m_configDir + QStringLiteral("/enrollment.json");
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return;
    const QByteArray raw = f.readAll();
    f.close();
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        if (!raw.trimmed().isEmpty())
            backupCorruptJsonFile(path);
        return;
    }
    const QJsonObject obj = doc.object();
    m_enrolledDeviceId = obj.value(QStringLiteral("deviceId")).toString().trimmed();
    m_enrolledEmail = obj.value(QStringLiteral("email")).toString().trimmed();
    m_enrolledCreatorDid = obj.value(QStringLiteral("creatorDid")).toString().trimmed();
    m_ricGatewayUrl = obj.value(QStringLiteral("ricGatewayUrl")).toString().trimmed();
    m_sentinelApiUrl = obj.value(QStringLiteral("sentinelApiUrl")).toString().trimmed();
    m_sentinelRefreshToken = obj.value(QStringLiteral("sentinelRefreshToken")).toString().trimmed();
}

void Backend::saveEnrollment() const {
    const QString path = m_configDir + QStringLiteral("/enrollment.json");
    if (m_enrolledDeviceId.isEmpty()) {
        QFile::remove(path);
        return;
    }
    QJsonObject obj;
    obj.insert(QStringLiteral("deviceId"), m_enrolledDeviceId);
    obj.insert(QStringLiteral("email"), m_enrolledEmail);
    if (!m_enrolledCreatorDid.isEmpty())
        obj.insert(QStringLiteral("creatorDid"), m_enrolledCreatorDid);
    if (!m_ricGatewayUrl.isEmpty())
        obj.insert(QStringLiteral("ricGatewayUrl"), m_ricGatewayUrl);
    if (!m_sentinelApiUrl.isEmpty())
        obj.insert(QStringLiteral("sentinelApiUrl"), m_sentinelApiUrl);
    if (!m_sentinelRefreshToken.isEmpty())
        obj.insert(QStringLiteral("sentinelRefreshToken"), m_sentinelRefreshToken);
    obj.insert(QStringLiteral("updatedAt"), QDateTime::currentSecsSinceEpoch());
    omarchy::fs::writeAtomicFile(path, QJsonDocument(obj).toJson(QJsonDocument::Indented), /*ownerOnly=*/true);
}

QString Backend::sentinelRefreshUrl(const QString &sentinelApiBase, const QString &mvcOrigin) {
    QString apiBase = sentinelApiBase.trimmed();
    const bool safeProvided = !apiBase.isEmpty() && !apiBase.contains(QLatin1Char(' '))
                              && !apiBase.contains(QLatin1Char('\n')) && !apiBase.contains(QLatin1Char('\r'))
                              && (apiBase.startsWith(QStringLiteral("https://"), Qt::CaseInsensitive)
                                  || isLoopbackHttp(apiBase));
    if (!safeProvided) {
        const QString origin = resolveOrigin(mvcOrigin);
        const bool isDev = origin.contains(QStringLiteral("dev.")) || origin.contains(QStringLiteral("127.0.0.1"))
                           || origin.contains(QStringLiteral("localhost"));
        apiBase = isDev ? QStringLiteral("https://dev-sentinel.ocmeregistry.com")
                        : QStringLiteral("https://sentinel.ocmeregistry.com");
    }
    while (apiBase.endsWith(QLatin1Char('/')))
        apiBase.chop(1);
    if (!apiBase.endsWith(QStringLiteral("/api")))
        apiBase += QStringLiteral("/api");
    return apiBase + QStringLiteral("/auth/refresh");
}

void Backend::ensureSentinelAccessToken(TokenCallback callback, bool forceRefresh) {
    if (!callback)
        return;

    const qint64 nowSec = QDateTime::currentSecsSinceEpoch();
    if (!forceRefresh && !m_sentinelAccessToken.isEmpty()) {
        const qint64 expSec = jwtExpiresAtSec(m_sentinelAccessToken);
        if (expSec > nowSec + 60) {
            callback(true, m_sentinelAccessToken, QString());
            return;
        }
    }

    if (m_sentinelRefreshToken.isEmpty()) {
        callback(false, QString(), tr("Verify your email in Omarchy Rocks to activate creator uploads."));
        return;
    }

    m_pendingTokenCallbacks.append(std::move(callback));
    if (m_sentinelRefreshing)
        return; // Single-flight serialized refresh (Sentinel rotates & revokes the old token immediately).

    m_sentinelRefreshing = true;
    const int enrollGen = m_enrollGen;
    const QString refreshEndpoint = sentinelRefreshUrl(m_sentinelApiUrl, m_mvcOrigin);

    QNetworkRequest req((QUrl(refreshEndpoint)));
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json; charset=utf-8"));
    req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUserAgent));
    req.setRawHeader("Accept", "application/json");
    req.setTransferTimeout(10000);

    QJsonObject body;
    body.insert(QStringLiteral("refresh_token"), m_sentinelRefreshToken);
    QNetworkReply *reply = m_network.post(req, QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, enrollGen] {
        reply->deleteLater();
        m_sentinelRefreshing = false;

        auto callbacks = std::move(m_pendingTokenCallbacks);
        m_pendingTokenCallbacks.clear();

        if (enrollGen != m_enrollGen) {
            const QString errMsg = tr("Creator session expired — verify your email again to upload.");
            for (const auto &cb : callbacks)
                cb(false, QString(), errMsg);
            return;
        }

        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QJsonObject res = QJsonDocument::fromJson(reply->readAll()).object();
        const QString newAccess = res.value(QStringLiteral("access_token")).toString().trimmed();
        const QString newRefresh = res.value(QStringLiteral("refresh_token")).toString().trimmed();

        if (reply->error() == QNetworkReply::NoError && httpStatus >= 200 && httpStatus < 300
            && !newAccess.isEmpty()) {
            m_sentinelAccessToken = newAccess;
            if (!newRefresh.isEmpty())
                m_sentinelRefreshToken = newRefresh;
            // Atomically persist rotated refresh_token (0600) BEFORE resuming any queued caller.
            saveEnrollment();
            emit enrollmentChanged();
            for (const auto &cb : callbacks)
                cb(true, m_sentinelAccessToken, QString());
            return;
        }

        if (httpStatus == 401 || httpStatus == 403) {
            m_sentinelAccessToken.clear();
            m_sentinelRefreshToken.clear();
            saveEnrollment();
            emit enrollmentChanged();
            const QString errMsg = tr("Creator session expired — verify your email again to upload.");
            for (const auto &cb : callbacks)
                cb(false, QString(), errMsg);
            return;
        }

        const QString errMsg = httpStatus > 0
                                   ? tr("Unable to refresh creator session (HTTP %1).").arg(httpStatus)
                                   : tr("Network error refreshing creator session.");
        for (const auto &cb : callbacks)
            cb(false, QString(), errMsg);
    });
}

void Backend::startEnrollment(const QString &email) {
    const QString cleaned = email.trimmed().toLower();
    static const QRegularExpression emailRe(QStringLiteral("^[^\\s@]+@[^\\s@]+\\.[^\\s@]+$"));
    if (!emailRe.match(cleaned).hasMatch()) {
        m_enrollError = tr("Please enter a valid email address.");
        emit enrollmentChanged();
        return;
    }
    if (!m_deviceIdentity.isValid()) {
        m_enrollError = tr("Unable to initialize local Ed25519 device key.");
        emit enrollmentChanged();
        return;
    }

    const int gen = ++m_enrollGen;
    m_enrollPollInFlight = false;
    m_enrollPollTimer.stop();
    m_enrollBusy = true;
    m_enrollWaiting = false;
    m_enrollError.clear();
    m_enrollStatus = tr("Sending magic link...");
    emit enrollmentChanged();

    const QString origin = resolveOrigin(m_mvcOrigin);
    QNetworkRequest req(QUrl(origin + QString::fromLatin1(kEnrollStartPath)));
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json; charset=utf-8"));
    req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUserAgent));
    req.setRawHeader("Accept", "application/json");
    req.setTransferTimeout(10000);

    const QString hostName = QHostInfo::localHostName().trimmed();
    QJsonObject body;
    body.insert(QStringLiteral("email"), cleaned);
    body.insert(QStringLiteral("devicePubKey"), m_deviceIdentity.publicKeyBase64Url());
    body.insert(QStringLiteral("deviceName"),
                hostName.isEmpty() ? QStringLiteral("Omarchy Linux") : (QStringLiteral("Omarchy · ") + hostName.left(40)));
    body.insert(QStringLiteral("platform"), QStringLiteral("omarchy-linux"));
    body.insert(QStringLiteral("appVersion"), QString::fromLatin1(kAppVersion));

    QNetworkReply *reply = m_network.post(req, QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, cleaned, gen] {
        reply->deleteLater();
        if (gen != m_enrollGen)
            return;
        m_enrollBusy = false;
        const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QJsonObject res = QJsonDocument::fromJson(reply->readAll()).object();
        if (reply->error() != QNetworkReply::NoError || code < 200 || code >= 300 || !res.value(QStringLiteral("ok")).toBool()) {
            const QString msg = res.value(QStringLiteral("message")).toString();
            m_enrollError = msg.isEmpty()
                ? tr("Could not send verification email right now. Please try again.")
                : msg;
            m_enrollStatus.clear();
            emit enrollmentChanged();
            return;
        }
        m_pendingEnrollId = res.value(QStringLiteral("enrollId")).toString();
        m_pendingPollToken = res.value(QStringLiteral("pollToken")).toString();
        m_enrollWaiting = true;
        m_enrollError.clear();
        m_enrollStatus = tr("Magic link sent to %1 — click it on your computer or phone.").arg(cleaned);
        const int intervalMs = qBound(1500, res.value(QStringLiteral("pollIntervalMs")).toInt(2000), 10000);
        m_enrollPollTimer.start(intervalMs);
        emit enrollmentChanged();
    });
}

void Backend::pollEnrollmentStatus() {
    if (!m_enrollWaiting || m_pendingEnrollId.isEmpty() || m_pendingPollToken.isEmpty()) {
        m_enrollPollTimer.stop();
        return;
    }
    if (m_enrollPollInFlight)
        return;
    m_enrollPollInFlight = true;
    const int gen = m_enrollGen;

    const QString origin = resolveOrigin(m_mvcOrigin);
    QNetworkRequest req(QUrl(origin + QString::fromLatin1(kEnrollPollPath)));
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json; charset=utf-8"));
    req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUserAgent));
    req.setTransferTimeout(6000);

    QJsonObject body;
    body.insert(QStringLiteral("enrollId"), m_pendingEnrollId);
    body.insert(QStringLiteral("pollToken"), m_pendingPollToken);

    QNetworkReply *reply = m_network.post(req, QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [this, reply, gen] {
        reply->deleteLater();
        m_enrollPollInFlight = false;
        if (gen != m_enrollGen || !m_enrollWaiting)
            return;
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QJsonObject res = QJsonDocument::fromJson(reply->readAll()).object();
        const QString st = res.value(QStringLiteral("status")).toString();
        if (httpStatus == 503 || httpStatus == 403) {
            m_enrollPollTimer.stop();
            m_pendingEnrollId.clear();
            m_pendingPollToken.clear();
            m_enrollWaiting = false;
            m_enrollStatus.clear();
            m_enrollError = httpStatus == 503
                                ? tr("Channel enrollment is temporarily paused. Please try again shortly.")
                                : tr("Enrollment request was rejected. Please request a fresh magic link.");
            emit enrollmentChanged();
            return;
        }
        if (st == QStringLiteral("enrolled")) {
            m_enrollPollTimer.stop();
            m_pendingEnrollId.clear();
            m_pendingPollToken.clear();
            m_enrollWaiting = false;
            m_enrollBusy = false;
            m_enrollError.clear();
            m_enrollStatus.clear();
            m_enrolledDeviceId = res.value(QStringLiteral("deviceId")).toString().trimmed();
            m_enrolledEmail = res.value(QStringLiteral("email")).toString().trimmed();
            m_enrolledCreatorDid = res.value(QStringLiteral("creatorDid")).toString().trimmed();
            const QString ricUrl = res.value(QStringLiteral("ricGatewayUrl")).toString().trimmed();
            if (!ricUrl.isEmpty())
                m_ricGatewayUrl = ricUrl;
            const QString sentUrl = res.value(QStringLiteral("sentinelApiUrl")).toString().trimmed();
            if (!sentUrl.isEmpty())
                m_sentinelApiUrl = sentUrl;
            const QString accessTok = res.value(QStringLiteral("accessToken")).toString().trimmed();
            const QString refreshTok = res.value(QStringLiteral("refreshToken")).toString().trimmed();
            if (!accessTok.isEmpty())
                m_sentinelAccessToken = accessTok;
            if (!refreshTok.isEmpty())
                m_sentinelRefreshToken = refreshTok;
            saveEnrollment();
            emit enrollmentChanged();
            emit enrollmentCompleted();
            showToast(tr("Unlocked as %1 — tuning AI Music Video Channel").arg(m_enrolledEmail),
                      QStringLiteral("success"));
            tuneChannelById(QStringLiteral("mvc-live"), false);
        } else if (st == QStringLiteral("expired") || httpStatus == 404) {
            m_enrollPollTimer.stop();
            m_pendingEnrollId.clear();
            m_pendingPollToken.clear();
            m_enrollWaiting = false;
            m_enrollStatus.clear();
            m_enrollError = tr("Verification link expired. Request a fresh link to continue.");
            emit enrollmentChanged();
        }
    });
}

void Backend::cancelEnrollment() {
    ++m_enrollGen;
    m_enrollPollInFlight = false;
    m_enrollPollTimer.stop();
    m_pendingEnrollId.clear();
    m_pendingPollToken.clear();
    m_enrollBusy = false;
    m_enrollWaiting = false;
    m_enrollStatus.clear();
    m_enrollError.clear();
    emit enrollmentChanged();
}

void Backend::unlinkDevice() {
    ++m_enrollGen;
    m_enrollPollInFlight = false;
    m_enrollPollTimer.stop();
    if (!m_enrolledDeviceId.isEmpty() && m_deviceIdentity.isValid()) {
        const QString origin = resolveOrigin(m_mvcOrigin);
        QNetworkRequest req(QUrl(origin + QString::fromLatin1(kEnrollRevokePath)));
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUserAgent));
        req.setTransferTimeout(8000);
        const qint64 tsSec = QDateTime::currentSecsSinceEpoch();
        const QByteArray msg = QStringLiteral("AIMVC_REVOKE_V1\n%1\n%2")
                                   .arg(m_enrolledDeviceId)
                                   .arg(tsSec)
                                   .toUtf8();
        req.setRawHeader("X-AIMVC-Device-Id", m_enrolledDeviceId.toUtf8());
        req.setRawHeader("X-AIMVC-Timestamp", QByteArray::number(tsSec));
        req.setRawHeader("X-AIMVC-Signature", m_deviceIdentity.signBase64Url(msg).toUtf8());
        QNetworkReply *reply = m_network.post(req, QByteArray());
        connect(reply, &QNetworkReply::finished, reply, &QObject::deleteLater);
    }
    m_sessionRefreshTimer.stop();
    m_enrolledDeviceId.clear();
    m_enrolledEmail.clear();
    m_enrolledCreatorDid.clear();
    m_ricGatewayUrl.clear();
    m_sentinelApiUrl.clear();
    m_sentinelAccessToken.clear();
    m_sentinelRefreshToken.clear();
    saveEnrollment();
    emit enrollmentChanged();
    showToast(tr("Device unlinked from Omarchy Rocks"));
}

void Backend::addM3uPlaylist(const QString &urlOrPath) {
    const QString trimmed = urlOrPath.trimmed();
    if (trimmed.isEmpty())
        return;

    if (trimmed.startsWith("http://", Qt::CaseInsensitive) || trimmed.startsWith("https://", Qt::CaseInsensitive)) {
        if (!m_playlistUrls.contains(trimmed)) {
            m_playlistUrls.append(trimmed);
            saveConfig();
        }
        showToast(tr("Loading M3U playlist..."));
        fetchM3uUrl(trimmed);
        return;
    }

    QFile file(trimmed);
    if (!file.open(QIODevice::ReadOnly)) {
        m_errorText = tr("Could not open playlist file");
        emit statusChanged();
        showToast(m_errorText, QStringLiteral("error"));
        return;
    }
    const QList<ChannelEntry> parsed = parseM3u(QString::fromUtf8(file.read(2 * 1024 * 1024)));
    for (const ChannelEntry &entry : parsed)
        m_m3uChannels.append(entry);
    rebuildChannels();
    showToast(tr("Added %Ln channels", "", static_cast<int>(parsed.size())), QStringLiteral("success"));
}

void Backend::fetchM3uUrl(const QString &url) {
    const int gen = m_m3uGen;
    QNetworkRequest req{QUrl(url)};
    req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kUserAgent));
    req.setTransferTimeout(kRequestTimeoutMs);
    QNetworkReply *reply = m_network.get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, gen] {
        reply->deleteLater();
        if (gen != m_m3uGen)
            return;
        if (reply->error() != QNetworkReply::NoError) {
            m_errorText = tr("Could not load M3U playlist");
            emit statusChanged();
            showToast(m_errorText, QStringLiteral("error"));
            return;
        }
        const QList<ChannelEntry> parsed = parseM3u(QString::fromUtf8(reply->read(2 * 1024 * 1024)));
        for (const ChannelEntry &entry : parsed)
            m_m3uChannels.append(entry);
        rebuildChannels();
        if (!parsed.isEmpty())
            showToast(tr("Added %Ln channels", "", static_cast<int>(parsed.size())), QStringLiteral("success"));
    });
}

void Backend::clearCustomPlaylists() {
    ++m_m3uGen;
    m_playlistUrls.clear();
    m_m3uChannels.clear();
    saveConfig();
    rebuildChannels();
    showToast(tr("Cleared custom M3U playlists"));
}

void Backend::showToast(const QString &message, const QString &kind) {
    if (message.trimmed().isEmpty())
        return;
    m_toastText = message.trimmed();
    m_toastKind = kind;
    ++m_toastSeq;
    emit toastChanged();
}

void Backend::handleIpcCommand(const QString &command) {
    const QString trimmed = command.trimmed();
    if (trimmed.startsWith(QStringLiteral("tune:"))) {
        const QString id = trimmed.mid(5).trimmed();
        if (id == QStringLiteral("mvc") || id == QStringLiteral("music-video-channel"))
            tuneChannelById(QStringLiteral("mvc-live"));
        else
            tuneChannelById(id);
    } else if (trimmed.startsWith(QStringLiteral("import:"))) {
        previewImportFromString(trimmed.mid(7).trimmed());
    } else if (trimmed == QStringLiteral("vault")) {
        emit openVaultRequested(false);
    } else if (trimmed == QStringLiteral("vault-play")) {
        emit openVaultRequested(true);
    }
    emit raiseWindowRequested();
}

QString Backend::loadOrCreateTvId() const {
    QDir().mkpath(m_configDir);
    const QString path = m_configDir + "/device.json";
    QFile in(path);
    if (in.open(QIODevice::ReadOnly)) {
        const QJsonObject obj = QJsonDocument::fromJson(in.readAll()).object();
        const QString existing = obj.value("tvId").toString();
        static const QRegularExpression hexRe("^[0-9a-f]{32}$");
        if (hexRe.match(existing).hasMatch())
            return existing;
    }

    const QString created = randomHex32();
    QJsonObject obj;
    obj.insert("tvId", created);
    omarchy::fs::writeAtomicFile(path, QJsonDocument(obj).toJson(QJsonDocument::Compact), /*ownerOnly=*/true);
    return created;
}

void Backend::loadConfig() {
    const QString path = m_configDir + "/config.json";
    QFile in(path);
    if (!in.open(QIODevice::ReadOnly))
        return;
    const QByteArray raw = in.readAll();
    in.close();
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        if (!raw.trimmed().isEmpty())
            backupCorruptJsonFile(path);
        return;
    }
    const QJsonObject obj = doc.object();
    if (obj.contains("musicVideoChannelEnabled"))
        m_mvcEnabled = obj.value("musicVideoChannelEnabled").toBool(true);
    if (obj.contains("mvcOrigin"))
        m_mvcOrigin = obj.value("mvcOrigin").toString().trimmed();
    if (obj.contains("playlistHubUrl")) {
        const QString hub = obj.value("playlistHubUrl").toString().trimmed();
        if (!hub.isEmpty())
            m_playlistHub.setHubUrl(hub);
    }
    if (obj.contains("communityFeedCursor"))
        m_communityFeedCursor = obj.value("communityFeedCursor").toString().trimmed();
    if (obj.contains("aimvcBrandTheme"))
        m_aimvcBrandTheme = obj.value("aimvcBrandTheme").toBool(true);
    if (obj.contains("activeSkinId")) {
        const QString s = obj.value("activeSkinId").toString().trimmed().toLower();
        if (!s.isEmpty())
            m_activeSkinId = s;
    }
    if (obj.contains("autoTuneOnLaunch"))
        m_autoTuneOnLaunch = obj.value("autoTuneOnLaunch").toBool(true);
    if (obj.contains("uiZoom"))
        m_uiZoom = qBound(0.80, obj.value("uiZoom").toDouble(1.0), 1.45);
    if (obj.contains("ambientMode"))
        m_ambientMode = obj.value("ambientMode").toBool(true);
    if (obj.contains("aspectMode")) {
        m_aspectMode = qBound(0, obj.value("aspectMode").toInt(0), 2);
        m_fillScreen = (m_aspectMode == 1);
    } else if (obj.contains("fillScreen")) {
        m_fillScreen = obj.value("fillScreen").toBool(false);
        m_aspectMode = m_fillScreen ? 1 : 0;
    }
    if (obj.contains("autoHideHud"))
        m_autoHideHud = obj.value("autoHideHud").toBool(true);
    if (obj.contains("wheelVolumeEnabled"))
        m_wheelVolumeEnabled = obj.value("wheelVolumeEnabled").toBool(true);
    if (obj.contains("volume"))
        m_volume = qBound(0.0, obj.value("volume").toDouble(1.0), 1.0);
    if (obj.contains("youtubeConnectorEnabled"))
        m_connectors.setYoutubeEnabled(obj.value("youtubeConnectorEnabled").toBool(true));
    if (obj.contains("peertubeConnectorEnabled"))
        m_connectors.setPeertubeEnabled(obj.value("peertubeConnectorEnabled").toBool(true));
    if (obj.contains("archiveConnectorEnabled"))
        m_connectors.setArchiveEnabled(obj.value("archiveConnectorEnabled").toBool(true));
    if (obj.contains("nasaConnectorEnabled"))
        m_connectors.setNasaEnabled(obj.value("nasaConnectorEnabled").toBool(true));
    if (obj.contains("cccConnectorEnabled"))
        m_connectors.setCccEnabled(obj.value("cccConnectorEnabled").toBool(true));
    if (obj.contains("iptvOrgConnectorEnabled"))
        m_connectors.setIptvOrgEnabled(obj.value("iptvOrgConnectorEnabled").toBool(true));
    if (obj.contains("localMediaEnabled"))
        m_connectors.setLocalMediaEnabled(obj.value("localMediaEnabled").toBool(true));
    if (obj.contains("localMediaDir")) {
        const QString d = obj.value("localMediaDir").toString().trimmed();
        if (!d.isEmpty())
            m_connectors.setLocalMediaDir(d);
    }
    const QJsonArray arr = obj.value("playlists").toArray();
    for (const QJsonValue &v : arr) {
        const QString u = v.toString().trimmed();
        if (!u.isEmpty())
            m_playlistUrls.append(u);
    }
    const QJsonArray favs = obj.value("favorites").toArray();
    for (const QJsonValue &v : favs) {
        const QString id = v.toString().trimmed();
        if (!id.isEmpty())
            m_favorites.insert(id);
    }
}

void Backend::saveConfig() const {
    QJsonObject obj;
    obj.insert("musicVideoChannelEnabled", m_mvcEnabled);
    obj.insert("mvcOrigin", m_mvcOrigin);
    obj.insert("playlistHubUrl", m_playlistHub.hubUrl());
    if (!m_communityFeedCursor.isEmpty())
        obj.insert("communityFeedCursor", m_communityFeedCursor);
    obj.insert("aimvcBrandTheme", m_aimvcBrandTheme);
    obj.insert("activeSkinId", m_activeSkinId);
    obj.insert("autoTuneOnLaunch", m_autoTuneOnLaunch);
    obj.insert("uiZoom", m_uiZoom);
    obj.insert("ambientMode", m_ambientMode);
    obj.insert("fillScreen", m_fillScreen);
    obj.insert("aspectMode", m_aspectMode);
    obj.insert("autoHideHud", m_autoHideHud);
    obj.insert("wheelVolumeEnabled", m_wheelVolumeEnabled);
    obj.insert("volume", m_volume);
    obj.insert("youtubeConnectorEnabled", m_connectors.youtubeEnabled());
    obj.insert("peertubeConnectorEnabled", m_connectors.peertubeEnabled());
    obj.insert("archiveConnectorEnabled", m_connectors.archiveEnabled());
    obj.insert("nasaConnectorEnabled", m_connectors.nasaEnabled());
    obj.insert("cccConnectorEnabled", m_connectors.cccEnabled());
    obj.insert("iptvOrgConnectorEnabled", m_connectors.iptvOrgEnabled());
    obj.insert("localMediaEnabled", m_connectors.localMediaEnabled());
    obj.insert("localMediaDir", m_connectors.localMediaDir());
    QJsonArray arr;
    for (const QString &u : m_playlistUrls)
        arr.append(u);
    obj.insert("playlists", arr);
    QJsonArray favs;
    for (const QString &id : m_favorites)
        favs.append(id);
    obj.insert("favorites", favs);
    omarchy::fs::writeAtomicFile(m_configDir + "/config.json", QJsonDocument(obj).toJson(QJsonDocument::Indented));
}

void Backend::loadSmartChannels() {
    const QString path = m_configDir + QStringLiteral("/smart-channels.json");
    QFile in(path);
    if (!in.open(QIODevice::ReadOnly))
        return;
    const QByteArray raw = in.readAll();
    in.close();
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &err);
    if (err.error != QJsonParseError::NoError || !doc.isArray()) {
        if (!raw.trimmed().isEmpty())
            backupCorruptJsonFile(path);
        return;
    }
    const QJsonArray arr = doc.array();
    QSet<QString> seenIds;
    for (const QJsonValue &v : arr) {
        SmartChannel sc = SmartChannel::fromJson(v.toObject());
        if (!sc.id.isEmpty() && !sc.title.isEmpty() && !seenIds.contains(sc.id)) {
            seenIds.insert(sc.id);
            if (sc.subtitle.isEmpty())
                refreshSmartChannelSubtitle(sc);
            m_smartChannels.append(sc);
        }
    }
}

void Backend::saveSmartChannels() const {
    QJsonArray arr;
    for (const SmartChannel &sc : m_smartChannels)
        arr.append(sc.toJson());
    omarchy::fs::writeAtomicFile(m_configDir + QStringLiteral("/smart-channels.json"),
                                 QJsonDocument(arr).toJson(QJsonDocument::Indented));
}

void Backend::loadWatchHistory() {
    QFile in(m_configDir + QStringLiteral("/watch-history.json"));
    if (!in.open(QIODevice::ReadOnly))
        return;
    for (const QJsonValue &v : QJsonDocument::fromJson(in.readAll()).array()) {
        const QString id = v.toString().trimmed();
        if (!id.isEmpty())
            m_watchHistory.append(id);
    }
}

void Backend::recordWatchHistory(const QString &itemId) {
    if (itemId.trimmed().isEmpty())
        return;
    m_watchHistory.removeAll(itemId);
    m_watchHistory.prepend(itemId);
    while (m_watchHistory.size() > 200)
        m_watchHistory.removeLast();
    QJsonArray arr;
    for (const QString &id : m_watchHistory)
        arr.append(id);
    omarchy::fs::writeAtomicFile(m_configDir + QStringLiteral("/watch-history.json"),
                                 QJsonDocument(arr).toJson(QJsonDocument::Compact));
}

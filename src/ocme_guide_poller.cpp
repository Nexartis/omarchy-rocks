#include "ocme_guide_poller.h"

#include <QDateTime>
#include <QHostAddress>
#include <QHostInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QUrlQuery>
#include <cmath>
#include <memory>

#include "playlist_codec.h"

namespace {

QString formatTime12h(const QString &hhmm) {
    const QString clean = OcmeDirectoryClient::sanitizeText(hhmm, 16);
    const QStringList parts = clean.split(QLatin1Char(':'));
    if (parts.size() < 2)
        return clean;
    bool ok = false;
    int h = parts[0].toInt(&ok);
    if (!ok || h < 0 || h > 23)
        return clean;
    const QString m = parts[1].left(2);
    const QString ap = h >= 12 ? QStringLiteral("PM") : QStringLiteral("AM");
    if (h == 0)
        h = 12;
    else if (h > 12)
        h -= 12;
    return QStringLiteral("%1:%2 %3").arg(h).arg(m, ap);
}

QString sanitizeHandle(const QString &raw) {
    QString h = OcmeDirectoryClient::sanitizeText(raw, 40);
    if (h.startsWith(QLatin1Char('@')))
        h = h.mid(1);
    return h;
}

QString deriveDomainFromUrl(const QString &urlStr) {
    const QUrl u(urlStr);
    QString host = u.host().toLower();
    if (host.startsWith(QStringLiteral("www.")))
        host = host.mid(4);
    return host;
}

bool isLoopbackHttpOrigin(const QString &origin) {
    const QUrl u(origin, QUrl::StrictMode);
    if (!u.isValid() || u.isRelative()
        || (u.scheme() != QStringLiteral("http") && u.scheme() != QStringLiteral("https"))) {
        return false;
    }
    if (!u.userInfo().isEmpty() || !u.userName().isEmpty() || !u.password().isEmpty()
        || u.authority().contains(QLatin1Char('@'))) {
        return false;
    }
    const QString h = u.host().toLower();
    return h == QStringLiteral("127.0.0.1") || h == QStringLiteral("localhost") || h == QStringLiteral("::1");
}

bool isWellFormedDid(const QString &did) {
    if (did.size() < 12 || did.size() > 256)
        return false;
    if (!did.startsWith(QStringLiteral("did:webvh:")) && !did.startsWith(QStringLiteral("did:web:")))
        return false;
    for (const QChar c : did) {
        if (c.isSpace() || c.unicode() <= 0x1F || c.unicode() == 0x7F)
            return false;
    }
    return did.split(QLatin1Char(':'), Qt::SkipEmptyParts).size() >= 3;
}

} // namespace

QVariantMap OcmeShowrunnerAttribution::toVariantMap() const {
    if (!valid)
        return {};
    return {
        {QStringLiteral("valid"), true},
        {QStringLiteral("name"), name},
        {QStringLiteral("label"), label},
        {QStringLiteral("domain"), domain},
        {QStringLiteral("url"), url},
        {QStringLiteral("siteDid"), siteDid},
        {QStringLiteral("showrunnerDid"), showrunnerDid},
        {QStringLiteral("characterBadgeName"), characterBadgeName},
        {QStringLiteral("didVerified"), isWellFormedDid(showrunnerDid) || isWellFormedDid(siteDid)},
    };
}

QVariantMap OcmeSplitContributor::toVariantMap() const {
    QVariantMap m{
        {QStringLiteral("name"), name},
        {QStringLiteral("creatorDid"), creatorDid},
        {QStringLiteral("role"), role},
        {QStringLiteral("cubiUrl"), cubiUrl},
        {QStringLiteral("cubiDomain"), cubiDomain},
        {QStringLiteral("xHandle"), xHandle},
    };
    if (sharePercent >= 0.0)
        m.insert(QStringLiteral("sharePercent"), sharePercent);
    return m;
}

QVariantMap OcmeCreatorAttribution::toVariantMap() const {
    QVariantMap m{
        {QStringLiteral("name"), name},
        {QStringLiteral("creatorDid"), creatorDid},
        {QStringLiteral("xHandle"), xHandle},
        {QStringLiteral("cubiUrl"), cubiUrl},
        {QStringLiteral("cubiDomain"), cubiDomain},
        {QStringLiteral("role"), role},
        {QStringLiteral("itemCount"), itemCount},
    };
    if (sharePercent >= 0.0)
        m.insert(QStringLiteral("sharePercent"), sharePercent);
    return m;
}

QVariantMap OcmeProgramItem::toVariantMap() const {
    QVariantList splits;
    splits.reserve(splitContributors.size());
    for (const auto &sc : splitContributors)
        splits.append(sc.toVariantMap());
    return {
        {QStringLiteral("contentDid"), contentDid},
        {QStringLiteral("title"), title},
        {QStringLiteral("creatorName"), creatorName},
        {QStringLiteral("creatorDid"), creatorDid},
        {QStringLiteral("xHandle"), xHandle},
        {QStringLiteral("durationSeconds"), durationSeconds},
        {QStringLiteral("durationLabel"), PlaylistCodec::formatTotalDuration(durationSeconds)},
        {QStringLiteral("creatorCubiUrl"), creatorCubiUrl},
        {QStringLiteral("creatorCubiDomain"), creatorCubiDomain},
        {QStringLiteral("splitContributors"), splits},
    };
}

QVariantMap OcmeGoLiveState::toVariantMap() const {
    if (!active)
        return {};
    return {
        {QStringLiteral("active"), true},
        {QStringLiteral("showTitle"), showTitle},
        {QStringLiteral("hostName"), hostName},
        {QStringLiteral("hostCreatorDid"), hostCreatorDid},
        {QStringLiteral("hostXHandle"), hostXHandle},
        {QStringLiteral("startedAt"), startedAt},
        {QStringLiteral("autoSplice"), autoSplice},
    };
}

OcmeGuidePoller::OcmeGuidePoller(QNetworkAccessManager *nam, QObject *parent) : QObject(parent), m_nam(nam) {
    m_activeTimer.setInterval(kActiveNowPlayingIntervalMs);
    connect(&m_activeTimer, &QTimer::timeout, this, [this]() { refreshActiveChannel(/*forceWeekly=*/false); });

    m_networkTimer.setInterval(kNetworkNowPlayingIntervalMs);
    connect(&m_networkTimer, &QTimer::timeout, this, [this]() { refreshNetworkNowPlaying(/*force=*/false); });
}

OcmeGuidePoller::~OcmeGuidePoller() {
    stopPolling();
}

QString OcmeGuidePoller::ensureMiniPlayerQuery(const QString &nowPlayingUrl) {
    const QString trimmed = nowPlayingUrl.trimmed();
    if (trimmed.isEmpty())
        return {};
    QUrl u(trimmed, QUrl::StrictMode);
    if (!u.isValid() || u.isRelative())
        return {};
    QUrlQuery q(u);
    q.removeAllQueryItems(QStringLiteral("source"));
    q.addQueryItem(QStringLiteral("source"), QStringLiteral("mini-player"));
    u.setQuery(q);
    return u.toString(QUrl::FullyEncoded);
}

bool OcmeGuidePoller::isAllowedPollUrl(const QUrl &url, bool allowLoopback) const {
    if (!url.isValid() || url.isRelative())
        return false;
    if (!OcmeDirectoryClient::normalizeHttpsUrl(url.toString(QUrl::FullyEncoded)).isEmpty())
        return true;
    if (allowLoopback && isLoopbackHttpOrigin(url.toString(QUrl::FullyEncoded)))
        return true;
    return false;
}

void OcmeGuidePoller::setChannels(const QList<OcmeChannel> &channels, const QString &ch01OriginOverride) {
    // Bump generation & abort stale in-flight replies so removed/updated channel targets cannot commit old metadata.
    ++m_generation;
    m_npQueue.clear();
    m_npQueued.clear();
    m_npInFlight.clear();
    m_weeklyInFlight.clear();
    for (const auto &r : m_activeReplies) {
        if (r) {
            r->disconnect(this);
            r->abort();
            r->deleteLater();
        }
    }
    m_activeReplies.clear();

    m_targets.clear();
    m_targetOrder.clear();
    QSet<QString> validIds;
    for (const OcmeChannel &ch : channels) {
        if (ch.directoryVisibility == QStringLiteral("hidden"))
            continue;
        TargetChannel t;
        t.localChannelId = ch.canonicalLocalChannelId();
        t.playable = ch.isPlayable();

        if (t.localChannelId == QStringLiteral("mvc-live") && !ch01OriginOverride.trimmed().isEmpty()) {
            const QString trimmed = ch01OriginOverride.trimmed();
            const QString norm = OcmeDirectoryClient::normalizeHttpsOrigin(trimmed);
            if (!norm.isEmpty()) {
                t.publicOrigin = norm;
            } else if (isLoopbackHttpOrigin(trimmed)) {
                t.publicOrigin = trimmed;
                while (t.publicOrigin.endsWith(QLatin1Char('/')))
                    t.publicOrigin.chop(1);
                t.allowLoopback = true;
            } else {
                t.publicOrigin = ch.publicOrigin;
            }
            t.nowPlayingUrl =
                ensureMiniPlayerQuery(t.publicOrigin + QStringLiteral("/api/broadcasts/schedule/weekly/now-playing"));
            t.weeklyScheduleUrl = t.publicOrigin + QStringLiteral("/api/broadcasts/schedule/weekly");
        } else {
            t.publicOrigin = ch.publicOrigin;
            t.nowPlayingUrl = ensureMiniPlayerQuery(ch.nowPlayingUrl);
            if (t.nowPlayingUrl.isEmpty() && !t.publicOrigin.isEmpty()) {
                t.nowPlayingUrl = ensureMiniPlayerQuery(
                    t.publicOrigin + QStringLiteral("/api/broadcasts/schedule/weekly/now-playing"));
            }
            t.weeklyScheduleUrl = t.publicOrigin + QStringLiteral("/api/broadcasts/schedule/weekly");
        }

        if (!t.localChannelId.isEmpty() && !t.nowPlayingUrl.isEmpty()) {
            m_targets.insert(t.localChannelId, t);
            m_targetOrder.append(t.localChannelId);
            validIds.insert(t.localChannelId);
        }
    }

    // Prune stale live states and schedule caches for channels removed from the directory.
    for (auto it = m_liveStates.begin(); it != m_liveStates.end();) {
        if (!validIds.contains(it.key()))
            it = m_liveStates.erase(it);
        else
            ++it;
    }
    for (auto it = m_scheduleCache.begin(); it != m_scheduleCache.end();) {
        if (!validIds.contains(it.key())) {
            m_scheduleOrder.removeAll(it.key());
            it = m_scheduleCache.erase(it);
        } else {
            ++it;
        }
    }

    if (m_pollingActive) {
        refreshNetworkNowPlaying(/*force=*/true);
        if (!m_activeChannelId.isEmpty() && m_targets.contains(m_activeChannelId))
            refreshActiveChannel(/*forceWeekly=*/false);
    }
    emit networkStatsChanged();
}

void OcmeGuidePoller::setActiveChannel(const QString &localChannelId) {
    if (m_activeChannelId == localChannelId)
        return;
    m_activeChannelId = localChannelId;
    if (m_pollingActive && m_targets.contains(m_activeChannelId))
        refreshActiveChannel(/*forceWeekly=*/false);
}

void OcmeGuidePoller::setDiscoveryOpen(bool open) {
    m_discoveryOpen = open;
    if (open && m_pollingActive) {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (now - m_lastNetworkSweepMs >= kDiscoveryRefreshDebounceMs)
            refreshNetworkNowPlaying(/*force=*/false);
    }
}

void OcmeGuidePoller::startPolling() {
    m_pollingActive = true;
    if (!m_activeTimer.isActive())
        m_activeTimer.start();
    if (!m_networkTimer.isActive())
        m_networkTimer.start();
    refreshActiveChannel(/*forceWeekly=*/false);
    refreshNetworkNowPlaying(/*force=*/false);
}

void OcmeGuidePoller::stopPolling() {
    m_pollingActive = false;
    m_activeTimer.stop();
    m_networkTimer.stop();
    ++m_generation;
    m_npQueue.clear();
    m_npQueued.clear();
    m_npInFlight.clear();
    m_weeklyInFlight.clear();
    for (const auto &r : m_activeReplies) {
        if (r) {
            r->disconnect(this);
            r->abort();
            r->deleteLater();
        }
    }
    m_activeReplies.clear();
}

void OcmeGuidePoller::refreshActiveChannel(bool forceWeekly) {
    if (!m_nam || m_activeChannelId.isEmpty() || !m_targets.contains(m_activeChannelId))
        return;
    enqueueNowPlaying(m_activeChannelId, /*priority=*/true);
    ensureWeeklySchedule(m_activeChannelId, forceWeekly);
}

void OcmeGuidePoller::refreshNetworkNowPlaying(bool force) {
    if (!m_nam || m_targetOrder.isEmpty())
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    m_lastNetworkSweepMs = now;
    for (const QString &id : m_targetOrder) {
        const auto it = m_targets.constFind(id);
        if (it == m_targets.constEnd() || !it->playable)
            continue;
        const auto stateIt = m_liveStates.constFind(id);
        if (!force && stateIt != m_liveStates.constEnd() && (now - stateIt->fetchedAtMs) < 25000)
            continue;
        enqueueNowPlaying(id, /*priority=*/(id == m_activeChannelId));
    }
}

void OcmeGuidePoller::enqueueNowPlaying(const QString &localChannelId, bool priority) {
    if (!m_targets.contains(localChannelId) || m_npInFlight.contains(localChannelId)
        || m_npQueued.contains(localChannelId)) {
        return;
    }
    m_npQueued.insert(localChannelId);
    if (priority)
        m_npQueue.prepend(localChannelId);
    else
        m_npQueue.enqueue(localChannelId);
    pumpNowPlayingQueue();
}

void OcmeGuidePoller::pumpNowPlayingQueue() {
    if (!m_nam)
        return;
    while (m_npInFlight.size() < kMaxConcurrentNowPlaying && !m_npQueue.isEmpty()) {
        const QString id = m_npQueue.dequeue();
        m_npQueued.remove(id);
        const auto it = m_targets.constFind(id);
        if (it == m_targets.constEnd())
            continue;
        const QUrl url(it->nowPlayingUrl, QUrl::StrictMode);
        if (!isAllowedPollUrl(url, it->allowLoopback))
            continue;
        m_npInFlight.insert(id);
        fetchNowPlayingHop(*it, url, kMaxRedirects, m_generation);
    }
}

void OcmeGuidePoller::fetchNowPlayingHop(const TargetChannel &target, const QUrl &url, int redirectsRemaining,
                                         int gen) {
    if (!m_nam || gen != m_generation)
        return;

    auto startGet = [this, target, url, redirectsRemaining, gen]() {
        if (!m_nam || gen != m_generation)
            return;
        QNetworkRequest req(url);
        req.setTransferTimeout(kTimeoutMs);
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("OmarchyRocks/2.4.1"));
        req.setRawHeader("Accept", "application/json");

        QNetworkReply *reply = m_nam->get(req);
        m_activeReplies.append(reply);

        auto buf = std::make_shared<QByteArray>();
        auto oversized = std::make_shared<bool>(false);

        connect(reply, &QNetworkReply::downloadProgress, this, [reply, oversized](qint64 rec, qint64 total) {
            if (rec > kMaxNowPlayingBytes || total > kMaxNowPlayingBytes) {
                *oversized = true;
                reply->abort();
            }
        });
        connect(reply, &QNetworkReply::readyRead, this, [reply, buf, oversized]() {
            if (*oversized)
                return;
            const QByteArray chunk = reply->readAll();
            if (buf->size() + chunk.size() > kMaxNowPlayingBytes) {
                *oversized = true;
                reply->abort();
                return;
            }
            buf->append(chunk);
        });

        connect(reply, &QNetworkReply::finished, this,
                [this, reply, target, url, redirectsRemaining, gen, buf, oversized]() {
                    m_activeReplies.removeAll(reply);
                    reply->deleteLater();
                    if (gen != m_generation)
                        return;

                    const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                    if ((code == 301 || code == 302 || code == 303 || code == 307 || code == 308)
                        && redirectsRemaining > 0) {
                        const QUrl next = url.resolved(
                            reply->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl());
                        if (isAllowedPollUrl(next, target.allowLoopback)) {
                            fetchNowPlayingHop(target, next, redirectsRemaining - 1, gen);
                            return;
                        }
                    }

                    m_npInFlight.remove(target.localChannelId);

                    if (!*oversized && reply->error() == QNetworkReply::NoError && code >= 200 && code < 300) {
                        const QByteArray tail = reply->readAll();
                        if (buf->size() + tail.size() <= kMaxNowPlayingBytes) {
                            buf->append(tail);
                            const QString prevSlotId = m_liveStates.value(target.localChannelId).slotId;
                            OcmeChannelLiveState parsed =
                                parseNowPlayingPayload(*buf, target.localChannelId, target.publicOrigin);
                            parsed.fetchedAtMs = QDateTime::currentMSecsSinceEpoch();
                            parsed.reachable = true;
                            m_liveStates.insert(target.localChannelId, parsed);

                            if (!parsed.slotId.isEmpty() && parsed.slotId != prevSlotId
                                && m_scheduleCache.contains(target.localChannelId)) {
                                auto &cached = m_scheduleCache[target.localChannelId];
                                if (!cached.rawJson.isEmpty()) {
                                    cached.scheduleSlots = parseWeeklySchedulePayload(cached.rawJson, parsed.slotId,
                                                                                      target.publicOrigin);
                                    if (target.localChannelId == m_activeChannelId)
                                        emit activeScheduleChanged(target.localChannelId);
                                }
                            }

                            emit channelLiveStateChanged(target.localChannelId);
                            emit networkStatsChanged();
                        }
                    }

                    pumpNowPlayingQueue();
                });
    };

    if (target.allowLoopback) {
        startGet();
        return;
    }
    QPointer<OcmeGuidePoller> guard(this);
    QHostInfo::lookupHost(url.host(), this, [guard, target, gen, startGet](const QHostInfo &info) {
        if (!guard || gen != guard->m_generation)
            return;
        const QList<QHostAddress> addrs = info.addresses();
        bool allGlobal = (info.error() == QHostInfo::NoError && !addrs.isEmpty());
        for (const QHostAddress &a : addrs) {
            if (!OcmeDirectoryClient::isGlobalIpAddress(a)) {
                allGlobal = false;
                break;
            }
        }
        if (!allGlobal) {
            guard->m_npInFlight.remove(target.localChannelId);
            guard->pumpNowPlayingQueue();
            return;
        }
        startGet();
    });
}

void OcmeGuidePoller::ensureWeeklySchedule(const QString &localChannelId, bool force) {
    if (!m_nam || m_weeklyInFlight.contains(localChannelId))
        return;
    const auto it = m_targets.constFind(localChannelId);
    if (it == m_targets.constEnd() || !it->playable)
        return;
    const auto stIt = m_liveStates.constFind(localChannelId);
    if (stIt != m_liveStates.constEnd() && stIt->channelMode == QStringLiteral("test"))
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const auto cacheIt = m_scheduleCache.constFind(localChannelId);
    if (!force && cacheIt != m_scheduleCache.constEnd() && (now - cacheIt->fetchedAtMs) < kWeeklyScheduleTtlMs) {
        if (localChannelId == m_activeChannelId)
            emit activeScheduleChanged(localChannelId);
        return;
    }
    const QUrl url(it->weeklyScheduleUrl, QUrl::StrictMode);
    if (!isAllowedPollUrl(url, it->allowLoopback))
        return;
    m_weeklyInFlight.insert(localChannelId);
    fetchWeeklyScheduleHop(*it, url, kMaxRedirects, m_generation);
}

void OcmeGuidePoller::fetchWeeklyScheduleHop(const TargetChannel &target, const QUrl &url, int redirectsRemaining,
                                             int gen) {
    if (!m_nam || gen != m_generation)
        return;

    auto startGet = [this, target, url, redirectsRemaining, gen]() {
        if (!m_nam || gen != m_generation)
            return;
        QNetworkRequest req(url);
        req.setTransferTimeout(kTimeoutMs);
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("OmarchyRocks/2.4.1"));
        req.setRawHeader("Accept", "application/json");

        QNetworkReply *reply = m_nam->get(req);
        m_activeReplies.append(reply);

        auto buf = std::make_shared<QByteArray>();
        auto oversized = std::make_shared<bool>(false);

        connect(reply, &QNetworkReply::downloadProgress, this, [reply, oversized](qint64 rec, qint64 total) {
            if (rec > kMaxWeeklyBytes || total > kMaxWeeklyBytes) {
                *oversized = true;
                reply->abort();
            }
        });
        connect(reply, &QNetworkReply::readyRead, this, [reply, buf, oversized]() {
            if (*oversized)
                return;
            const QByteArray chunk = reply->readAll();
            if (buf->size() + chunk.size() > kMaxWeeklyBytes) {
                *oversized = true;
                reply->abort();
                return;
            }
            buf->append(chunk);
        });

        connect(reply, &QNetworkReply::finished, this,
                [this, reply, target, url, redirectsRemaining, gen, buf, oversized]() {
                    m_activeReplies.removeAll(reply);
                    reply->deleteLater();
                    if (gen != m_generation)
                        return;

                    const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                    if ((code == 301 || code == 302 || code == 303 || code == 307 || code == 308)
                        && redirectsRemaining > 0) {
                        const QUrl next = url.resolved(
                            reply->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl());
                        if (isAllowedPollUrl(next, target.allowLoopback)) {
                            fetchWeeklyScheduleHop(target, next, redirectsRemaining - 1, gen);
                            return;
                        }
                    }

                    m_weeklyInFlight.remove(target.localChannelId);
                    if (*oversized || reply->error() != QNetworkReply::NoError || code < 200 || code >= 300)
                        return;

                    const QByteArray tail = reply->readAll();
                    if (buf->size() + tail.size() > kMaxWeeklyBytes)
                        return;
                    buf->append(tail);

                    const QString curSlotId = m_liveStates.value(target.localChannelId).slotId;
                    const QVariantList parsedSlots = parseWeeklySchedulePayload(*buf, curSlotId, target.publicOrigin);
                    if (parsedSlots.isEmpty())
                        return;

                    if (!m_scheduleCache.contains(target.localChannelId)
                        && m_scheduleOrder.size() >= kMaxScheduleCacheEntries) {
                        const QString evict = m_scheduleOrder.takeFirst();
                        m_scheduleCache.remove(evict);
                    }
                    m_scheduleOrder.removeAll(target.localChannelId);
                    m_scheduleOrder.append(target.localChannelId);
                    m_scheduleCache.insert(target.localChannelId,
                                           CachedSchedule{QDateTime::currentMSecsSinceEpoch(), *buf, parsedSlots});

                    emit activeScheduleChanged(target.localChannelId);
                });
    };

    if (target.allowLoopback) {
        startGet();
        return;
    }
    QPointer<OcmeGuidePoller> guard(this);
    QHostInfo::lookupHost(url.host(), this, [guard, target, gen, startGet](const QHostInfo &info) {
        if (!guard || gen != guard->m_generation)
            return;
        const QList<QHostAddress> addrs = info.addresses();
        bool allGlobal = (info.error() == QHostInfo::NoError && !addrs.isEmpty());
        for (const QHostAddress &a : addrs) {
            if (!OcmeDirectoryClient::isGlobalIpAddress(a)) {
                allGlobal = false;
                break;
            }
        }
        if (!allGlobal) {
            guard->m_weeklyInFlight.remove(target.localChannelId);
            return;
        }
        startGet();
    });
}

const OcmeChannelLiveState *OcmeGuidePoller::liveState(const QString &localChannelId) const {
    const auto it = m_liveStates.constFind(localChannelId);
    return it == m_liveStates.constEnd() ? nullptr : &(*it);
}

QVariantList OcmeGuidePoller::scheduleSlotsFor(const QString &localChannelId) const {
    const auto it = m_scheduleCache.constFind(localChannelId);
    return it == m_scheduleCache.constEnd() ? QVariantList{} : it->scheduleSlots;
}

QVariantMap OcmeGuidePoller::networkStats() const {
    int total = m_targetOrder.size();
    int liveCount = 0;
    int standbyCount = 0;
    QSet<QString> showrunnerDomains;
    QSet<QString> creatorNames;

    for (const QString &id : m_targetOrder) {
        const auto targetIt = m_targets.constFind(id);
        const auto stateIt = m_liveStates.constFind(id);
        bool isLiveNow = false;
        if (stateIt != m_liveStates.constEnd()) {
            isLiveNow = stateIt->isLive && stateIt->channelMode != QStringLiteral("test");
            if (stateIt->showrunner.valid && !stateIt->showrunner.domain.isEmpty())
                showrunnerDomains.insert(stateIt->showrunner.domain.toLower());
            for (const auto &c : stateIt->creators) {
                if (!c.name.isEmpty())
                    creatorNames.insert(c.name.toLower());
            }
        } else if (targetIt != m_targets.constEnd() && targetIt->playable) {
            isLiveNow = false;
        }
        if (isLiveNow)
            ++liveCount;
        else
            ++standbyCount;
    }

    return {
        {QStringLiteral("totalChannels"), total},
        {QStringLiteral("liveChannels"), liveCount},
        {QStringLiteral("standbyChannels"), standbyCount},
        {QStringLiteral("showrunnerCount"), showrunnerDomains.size()},
        {QStringLiteral("creatorCount"), creatorNames.size()},
    };
}

OcmeChannelLiveState OcmeGuidePoller::parseNowPlayingPayload(const QByteArray &jsonBytes,
                                                             const QString &localChannelId,
                                                             const QString &publicOrigin) {
    OcmeChannelLiveState out;
    out.localChannelId = localChannelId;

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return out;

    QJsonObject obj = doc.object();
    if (obj.value(QStringLiteral("data")).isObject())
        obj = obj.value(QStringLiteral("data")).toObject();

    out.channelMode = OcmeDirectoryClient::sanitizeText(obj.value(QStringLiteral("channelMode")).toString(), 24).toLower();
    out.scheduleTimezone = OcmeDirectoryClient::sanitizeText(obj.value(QStringLiteral("timezone")).toString(), 64);
    out.updatedAt = OcmeDirectoryClient::sanitizeText(obj.value(QStringLiteral("updatedAt")).toString(), 64);

    // Fail-closed for test/standby channels so UI never shows stale live state or stream URLs.
    if (out.channelMode == QStringLiteral("test")) {
        out.isLive = false;
        return out;
    }

    out.isLive = obj.value(QStringLiteral("isLive")).toBool(true);

    const QJsonObject slot = obj.value(QStringLiteral("currentSlot")).toObject();
    const QJsonObject nextSlot = obj.value(QStringLiteral("nextSlot")).toObject();
    const QJsonObject item = obj.value(QStringLiteral("currentItem")).toObject();

    out.slotId = OcmeDirectoryClient::sanitizeText(slot.value(QStringLiteral("id")).toString(), 128);
    out.broadcastId = OcmeDirectoryClient::sanitizeText(slot.value(QStringLiteral("broadcastId")).toString(), 256);
    out.liveShowTitle = OcmeDirectoryClient::sanitizeText(slot.value(QStringLiteral("broadcastTitle")).toString(), 200);
    out.slotStartTime = OcmeDirectoryClient::sanitizeText(slot.value(QStringLiteral("startTime")).toString(), 16);
    out.slotEndTime = OcmeDirectoryClient::sanitizeText(slot.value(QStringLiteral("endTime")).toString(), 16);

    out.liveTrackTitle = OcmeDirectoryClient::sanitizeText(item.value(QStringLiteral("title")).toString(), 200);
    out.liveTrackCreator = OcmeDirectoryClient::sanitizeText(item.value(QStringLiteral("creatorName")).toString(), 120);
    if (out.liveShowTitle.isEmpty())
        out.liveShowTitle = out.liveTrackTitle;

    double prog = item.contains(QStringLiteral("progress"))
                      ? item.value(QStringLiteral("progress")).toDouble(0.0)
                      : obj.value(QStringLiteral("progress")).toDouble(0.0);
    if (!std::isfinite(prog))
        prog = 0.0;
    if (prog > 1.0)
        prog /= 100.0;
    out.liveProgress = qBound(0.0, prog, 1.0);
    out.elapsedMs = qMax<qint64>(0, static_cast<qint64>(item.value(QStringLiteral("elapsedMs")).toDouble(0.0)));
    out.remainingMs = qMax<qint64>(0, static_cast<qint64>(item.value(QStringLiteral("remainingMs")).toDouble(0.0)));

    out.nextSlotTitle =
        OcmeDirectoryClient::sanitizeText(nextSlot.value(QStringLiteral("broadcastTitle")).toString(), 200);
    out.nextSlotTime = formatTime12h(nextSlot.value(QStringLiteral("startTime")).toString());

    out.thumbnailUrl =
        OcmeDirectoryClient::resolvePublicHttpsUrl(slot.value(QStringLiteral("thumbnailUrl")).toString(), publicOrigin);
    out.streamUrl =
        OcmeDirectoryClient::resolvePublicHttpsUrl(obj.value(QStringLiteral("streamUrl")).toString(), publicOrigin);
    out.continuousStreamUrl = OcmeDirectoryClient::resolvePublicHttpsUrl(
        obj.value(QStringLiteral("continuousStreamUrl")).toString(), publicOrigin);

    const QJsonObject attr = obj.value(QStringLiteral("attribution")).toObject();
    if (!attr.isEmpty()) {
        const QJsonObject sr = attr.value(QStringLiteral("showrunner")).toObject();
        if (!sr.isEmpty()) {
            out.showrunner.name = OcmeDirectoryClient::sanitizeText(sr.value(QStringLiteral("name")).toString(), 120);
            out.showrunner.label = OcmeDirectoryClient::sanitizeText(sr.value(QStringLiteral("label")).toString(), 120);
            const QString rawUrl = sr.value(QStringLiteral("url")).toString().trimmed();
            out.showrunner.url = OcmeDirectoryClient::normalizeHttpsUrl(rawUrl);
            const QString rawDom = OcmeDirectoryClient::sanitizeText(sr.value(QStringLiteral("domain")).toString(), 160);
            // Always derive displayed domain from the validated HTTPS URL host so UI & click target cannot diverge.
            // If an explicit URL was supplied and rejected as unsafe, fail closed (do not fall back to raw domain).
            if (!out.showrunner.url.isEmpty()) {
                out.showrunner.domain = deriveDomainFromUrl(out.showrunner.url);
            } else if (rawUrl.isEmpty() && OcmeDirectoryClient::isPublicHostname(rawDom)) {
                out.showrunner.url = OcmeDirectoryClient::normalizeHttpsOrigin(QStringLiteral("https://") + rawDom);
                out.showrunner.domain = deriveDomainFromUrl(out.showrunner.url);
            }
            out.showrunner.siteDid = OcmeDirectoryClient::sanitizeText(sr.value(QStringLiteral("siteDid")).toString(), 256);
            out.showrunner.showrunnerDid =
                OcmeDirectoryClient::sanitizeText(sr.value(QStringLiteral("showrunnerDid")).toString(), 256);
            out.showrunner.characterBadgeName =
                OcmeDirectoryClient::sanitizeText(sr.value(QStringLiteral("characterBadgeName")).toString(), 80);
            out.showrunner.valid = !out.showrunner.name.isEmpty() || !out.showrunner.domain.isEmpty();
        }

        const QJsonArray creatorsArr = attr.value(QStringLiteral("creators")).toArray();
        for (const QJsonValue &v : creatorsArr) {
            if (out.creators.size() >= 64)
                break;
            if (!v.isObject())
                continue;
            const QJsonObject co = v.toObject();
            OcmeCreatorAttribution c;
            c.name = OcmeDirectoryClient::sanitizeText(co.value(QStringLiteral("name")).toString(), 120);
            if (c.name.isEmpty())
                continue;
            c.creatorDid = OcmeDirectoryClient::sanitizeText(co.value(QStringLiteral("creatorDid")).toString(), 256);
            c.xHandle = sanitizeHandle(co.value(QStringLiteral("xHandle")).toString());
            const QString rawCubiUrl = co.value(QStringLiteral("cubiUrl")).toString().trimmed();
            c.cubiUrl = OcmeDirectoryClient::normalizeHttpsUrl(rawCubiUrl);
            const QString rawCubiDom =
                OcmeDirectoryClient::sanitizeText(co.value(QStringLiteral("cubiDomain")).toString(), 160);
            if (!c.cubiUrl.isEmpty()) {
                c.cubiDomain = deriveDomainFromUrl(c.cubiUrl);
            } else if (rawCubiUrl.isEmpty() && OcmeDirectoryClient::isPublicHostname(rawCubiDom)) {
                c.cubiUrl = OcmeDirectoryClient::normalizeHttpsOrigin(QStringLiteral("https://") + rawCubiDom);
                c.cubiDomain = deriveDomainFromUrl(c.cubiUrl);
            }
            c.role = OcmeDirectoryClient::sanitizeText(co.value(QStringLiteral("role")).toString(), 40);
            if (co.value(QStringLiteral("sharePercent")).isDouble()) {
                const double sp = co.value(QStringLiteral("sharePercent")).toDouble();
                if (std::isfinite(sp) && sp >= 0.0 && sp <= 100.0)
                    c.sharePercent = sp;
            }
            c.itemCount = qBound(0, co.value(QStringLiteral("itemCount")).toInt(0), 1000);
            out.creators.append(c);
        }
    }

    QJsonArray progArr = attr.value(QStringLiteral("programItems")).toArray();
    if (progArr.isEmpty())
        progArr = obj.value(QStringLiteral("currentProgram")).toArray();

    for (const QJsonValue &v : progArr) {
        if (out.currentProgram.size() >= 100)
            break;
        if (!v.isObject())
            continue;
        const QJsonObject po = v.toObject();
        OcmeProgramItem pi;
        pi.contentDid = OcmeDirectoryClient::sanitizeText(po.value(QStringLiteral("contentDid")).toString(), 256);
        pi.title = OcmeDirectoryClient::sanitizeText(po.value(QStringLiteral("title")).toString(), 200);
        if (pi.title.isEmpty())
            continue;
        pi.creatorName = OcmeDirectoryClient::sanitizeText(po.value(QStringLiteral("creatorName")).toString(), 120);
        pi.creatorDid = OcmeDirectoryClient::sanitizeText(po.value(QStringLiteral("creatorDid")).toString(), 256);
        pi.xHandle = sanitizeHandle(po.value(QStringLiteral("xHandle")).toString());
        pi.durationSeconds = qBound(0, qRound(po.value(QStringLiteral("durationSeconds")).toDouble(0.0)), 86400);
        const QString rawItemUrl = po.value(QStringLiteral("creatorCubiUrl")).toString().trimmed();
        pi.creatorCubiUrl = OcmeDirectoryClient::normalizeHttpsUrl(rawItemUrl);
        const QString rawItemDom =
            OcmeDirectoryClient::sanitizeText(po.value(QStringLiteral("creatorCubiDomain")).toString(), 160);
        if (!pi.creatorCubiUrl.isEmpty()) {
            pi.creatorCubiDomain = deriveDomainFromUrl(pi.creatorCubiUrl);
        } else if (rawItemUrl.isEmpty() && OcmeDirectoryClient::isPublicHostname(rawItemDom)) {
            pi.creatorCubiUrl = OcmeDirectoryClient::normalizeHttpsOrigin(QStringLiteral("https://") + rawItemDom);
            pi.creatorCubiDomain = deriveDomainFromUrl(pi.creatorCubiUrl);
        }

        const QJsonArray splitsArr = po.value(QStringLiteral("splitContributors")).toArray();
        for (const QJsonValue &sv : splitsArr) {
            if (pi.splitContributors.size() >= 16)
                break;
            if (!sv.isObject())
                continue;
            const QJsonObject so = sv.toObject();
            OcmeSplitContributor sc;
            sc.name = OcmeDirectoryClient::sanitizeText(so.value(QStringLiteral("name")).toString(), 120);
            if (sc.name.isEmpty())
                continue;
            sc.creatorDid = OcmeDirectoryClient::sanitizeText(so.value(QStringLiteral("creatorDid")).toString(), 256);
            sc.role = OcmeDirectoryClient::sanitizeText(so.value(QStringLiteral("role")).toString(), 40);
            if (so.value(QStringLiteral("sharePercent")).isDouble()) {
                const double sp = so.value(QStringLiteral("sharePercent")).toDouble();
                if (std::isfinite(sp) && sp >= 0.0 && sp <= 100.0)
                    sc.sharePercent = sp;
            }
            const QString rawSplitUrl = so.value(QStringLiteral("cubiUrl")).toString().trimmed();
            sc.cubiUrl = OcmeDirectoryClient::normalizeHttpsUrl(rawSplitUrl);
            const QString rawSplitDom =
                OcmeDirectoryClient::sanitizeText(so.value(QStringLiteral("cubiDomain")).toString(), 160);
            if (!sc.cubiUrl.isEmpty()) {
                sc.cubiDomain = deriveDomainFromUrl(sc.cubiUrl);
            } else if (rawSplitUrl.isEmpty() && OcmeDirectoryClient::isPublicHostname(rawSplitDom)) {
                sc.cubiUrl = OcmeDirectoryClient::normalizeHttpsOrigin(QStringLiteral("https://") + rawSplitDom);
                sc.cubiDomain = deriveDomainFromUrl(sc.cubiUrl);
            }
            sc.xHandle = sanitizeHandle(so.value(QStringLiteral("xHandle")).toString());
            pi.splitContributors.append(sc);
        }
        out.currentProgram.append(pi);
    }

    const QJsonObject gl = obj.value(QStringLiteral("goLive")).toObject();
    if (!gl.isEmpty() && gl.value(QStringLiteral("active")).toBool(false)) {
        out.goLive.active = true;
        out.goLive.showTitle = OcmeDirectoryClient::sanitizeText(gl.value(QStringLiteral("showTitle")).toString(), 200);
        out.goLive.hostName = OcmeDirectoryClient::sanitizeText(gl.value(QStringLiteral("hostName")).toString(), 120);
        out.goLive.hostCreatorDid =
            OcmeDirectoryClient::sanitizeText(gl.value(QStringLiteral("hostCreatorDid")).toString(), 256);
        out.goLive.hostXHandle = sanitizeHandle(gl.value(QStringLiteral("hostXHandle")).toString());
        out.goLive.startedAt = OcmeDirectoryClient::sanitizeText(gl.value(QStringLiteral("startedAt")).toString(), 64);
        out.goLive.autoSplice = gl.value(QStringLiteral("autoSplice")).toBool(false);
    }

    return out;
}

QVariantList OcmeGuidePoller::parseWeeklySchedulePayload(const QByteArray &jsonBytes, const QString &currentSlotId,
                                                         const QString &publicOrigin) {
    QVariantList out;
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return out;
    QJsonObject root = doc.object();
    if (root.value(QStringLiteral("data")).isObject())
        root = root.value(QStringLiteral("data")).toObject();

    QStringList dayNames{
        QStringLiteral("Saturday"), QStringLiteral("Sunday"),   QStringLiteral("Monday"),
        QStringLiteral("Tuesday"),  QStringLiteral("Wednesday"), QStringLiteral("Thursday"),
        QStringLiteral("Friday"),
    };
    const QJsonArray daysArr = root.value(QStringLiteral("days")).toArray();
    if (daysArr.size() == 7) {
        dayNames.clear();
        for (const QJsonValue &d : daysArr)
            dayNames.append(OcmeDirectoryClient::sanitizeText(d.toString(), 24));
    }

    const QJsonArray slotsArr = root.value(QStringLiteral("slots")).toArray();
    QList<QVariantMap> parsed;
    int currentIdx = -1;
    for (const QJsonValue &v : slotsArr) {
        const QJsonObject s = v.toObject();
        const QString title = OcmeDirectoryClient::sanitizeText(s.value(QStringLiteral("broadcastTitle")).toString(), 200);
        if (title.isEmpty())
            continue;
        const QString id = OcmeDirectoryClient::sanitizeText(s.value(QStringLiteral("id")).toString(), 128);
        const int dayIdx = qBound(0, s.value(QStringLiteral("dayOfWeek")).toInt(0), 6);
        const QString startStr = formatTime12h(s.value(QStringLiteral("startTime")).toString());
        const QString endStr = formatTime12h(s.value(QStringLiteral("endTime")).toString());
        const int durSec = qBound(0, qRound(s.value(QStringLiteral("durationSeconds")).toDouble(0.0)), 86400);
        const bool isCur = !currentSlotId.isEmpty() && id == currentSlotId;
        if (isCur && currentIdx < 0)
            currentIdx = static_cast<int>(parsed.size());

        const QString rawThumb = s.value(QStringLiteral("thumbnailUrl")).toString();
        const QString safeThumb = publicOrigin.isEmpty()
                                      ? OcmeDirectoryClient::normalizeHttpsUrl(rawThumb)
                                      : OcmeDirectoryClient::resolvePublicHttpsUrl(rawThumb, publicOrigin);

        parsed.append(QVariantMap{
            {QStringLiteral("id"), id},
            {QStringLiteral("title"), title},
            {QStringLiteral("dayName"), dayNames.at(dayIdx)},
            {QStringLiteral("timeRange"), startStr + QStringLiteral(" – ") + endStr},
            {QStringLiteral("startTime"), startStr},
            {QStringLiteral("durationLabel"), PlaylistCodec::formatTotalDuration(durSec)},
            {QStringLiteral("thumbnailUrl"), safeThumb},
            {QStringLiteral("isCurrent"), isCur},
        });
    }

    if (parsed.isEmpty())
        return out;

    const int startAt = currentIdx >= 0 ? currentIdx : 0;
    const int count = qMin(static_cast<int>(parsed.size()), 12);
    for (int offset = 0; offset < count; ++offset) {
        QVariantMap slot = parsed.at((startAt + offset) % static_cast<int>(parsed.size()));
        slot.insert(QStringLiteral("position"),
                    offset == 0 ? QStringLiteral("now")
                                : (offset == 1 ? QStringLiteral("next") : QStringLiteral("later")));
        out.append(slot);
    }
    return out;
}

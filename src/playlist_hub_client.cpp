#include "playlist_hub_client.h"

#include <QJsonDocument>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QUrl>
#include <QUrlQuery>

#include "platform/app_identity.h"
#include "playlist_codec.h"

namespace {

constexpr const char *kDefaultPlaylistHubUrl = "https://aimvc-playlists-api.nexartis.workers.dev";
constexpr const char *kHubUserAgent = "OmarchyRocks/2.4.1 (Linux; Omarchy)";
constexpr int kRequestTimeoutMs = 15000;

QString normalizeHubBase(const QString &raw) {
    QString trimmed = raw.trimmed();
    while (trimmed.endsWith(QLatin1Char('/')))
        trimmed.chop(1);
    const QUrl u(trimmed);
    if (!u.isValid())
        return {};
    const QString scheme = u.scheme().toLower();
    const QString host = u.host().toLower();
    const bool isLoopback = (host == QStringLiteral("127.0.0.1") || host == QStringLiteral("localhost"));
    if (scheme == QStringLiteral("https") || (scheme == QStringLiteral("http") && isLoopback))
        return trimmed;
    return {};
}

QNetworkRequest makeJsonRequest(const QUrl &url, const QString &bearerToken = {},
                                const QString &deviceId = {}, const QString &creatorDid = {}) {
    QNetworkRequest req(url);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setTransferTimeout(kRequestTimeoutMs);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json; charset=utf-8"));
    req.setRawHeader("Accept", "application/json");
    req.setRawHeader("User-Agent", kHubUserAgent);
    if (!bearerToken.trimmed().isEmpty())
        req.setRawHeader("Authorization", QByteArray("Bearer ") + bearerToken.trimmed().toUtf8());
    if (!deviceId.trimmed().isEmpty())
        req.setRawHeader("X-AIMVC-Device-Id", deviceId.trimmed().toUtf8());
    if (!creatorDid.trimmed().isEmpty())
        req.setRawHeader("X-AIMVC-Creator-Did", creatorDid.trimmed().toUtf8());
    return req;
}

void finishJsonReply(QNetworkReply *reply, const QString &fallbackErr, PlaylistHubClient::JsonCallback cb) {
    const QByteArray raw = reply->readAll();
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QString netErr = reply->error() == QNetworkReply::NoError ? QString() : reply->errorString();
    reply->deleteLater();

    const QJsonObject obj = QJsonDocument::fromJson(raw).object();
    if (!netErr.isEmpty() || status < 200 || status >= 300 || !obj.value(QStringLiteral("ok")).toBool()) {
        const QString msg = obj.value(QStringLiteral("message")).toString(
            obj.value(QStringLiteral("error")).toString(netErr.isEmpty() ? fallbackErr : netErr));
        cb(false, obj, msg);
        return;
    }
    cb(true, obj, QString());
}

} // namespace

PlaylistHubClient::PlaylistHubClient(QObject *parent)
    : QObject(parent), m_hubUrl(defaultHubUrl()) {}

QString PlaylistHubClient::defaultHubUrl() {
    const QString envUrl = normalizeHubBase(AppIdentity{}.readEnv(QStringLiteral("PLAYLIST_HUB_URL")));
    if (!envUrl.isEmpty())
        return envUrl;
    return QString::fromLatin1(kDefaultPlaylistHubUrl);
}

void PlaylistHubClient::setHubUrl(const QString &url) {
    const QString clean = normalizeHubBase(url);
    if (!clean.isEmpty())
        m_hubUrl = clean;
}

QJsonObject PlaylistHubClient::buildPublishPayload(const SmartChannel &channel, const QString &authorHandle,
                                                   const QString &description, const QStringList &tags) {
    QJsonArray itemsArr;
    for (const MediaItem &item : channel.items) {
        if (!PlaylistCodec::isSafeExternalUrl(item.sourceUri, false))
            continue;
        QJsonObject obj;
        obj.insert(QStringLiteral("id"), item.id);
        obj.insert(QStringLiteral("title"), item.title);
        obj.insert(QStringLiteral("creator"), item.creator);
        obj.insert(QStringLiteral("connector"), item.connector.isEmpty() ? QStringLiteral("web") : item.connector);
        obj.insert(QStringLiteral("sourceUri"), item.sourceUri);
        obj.insert(QStringLiteral("durationSec"), qMax(0, item.durationSec));
        if (PlaylistCodec::isSafeExternalUrl(item.thumbnailUrl, false))
            obj.insert(QStringLiteral("thumbnailUrl"), item.thumbnailUrl);
        itemsArr.append(obj);
    }

    QStringList mergedTags = tags.isEmpty() ? channel.tags : tags;
    QJsonArray tagsArr;
    for (const QString &t : mergedTags) {
        const QString cleaned = t.trimmed();
        if (!cleaned.isEmpty())
            tagsArr.append(cleaned);
    }
    if (tagsArr.isEmpty() && !channel.folder.trimmed().isEmpty())
        tagsArr.append(channel.folder.trimmed());

    QString resolvedDesc = description.trimmed();
    if (resolvedDesc.isEmpty())
        resolvedDesc = channel.description.trimmed();
    if (resolvedDesc.isEmpty())
        resolvedDesc = channel.query.trimmed();

    QJsonObject payload;
    payload.insert(QStringLiteral("title"), channel.title.trimmed());
    if (!channel.subtitle.trimmed().isEmpty())
        payload.insert(QStringLiteral("subtitle"), channel.subtitle.trimmed());
    payload.insert(QStringLiteral("description"), resolvedDesc);
    if (!channel.genre.trimmed().isEmpty())
        payload.insert(QStringLiteral("genre"), channel.genre.trimmed());
    if (!channel.mood.trimmed().isEmpty())
        payload.insert(QStringLiteral("mood"), channel.mood.trimmed());
    if (!channel.curatorNote.trimmed().isEmpty())
        payload.insert(QStringLiteral("curatorNote"), channel.curatorNote.trimmed());
    if (!authorHandle.trimmed().isEmpty())
        payload.insert(QStringLiteral("authorHandle"), authorHandle.trimmed());
    payload.insert(QStringLiteral("tags"), tagsArr);
    payload.insert(QStringLiteral("shareUri"), PlaylistCodec::encodeShareUri(channel));
    payload.insert(QStringLiteral("items"), itemsArr);
    return payload;
}

bool PlaylistHubClient::parseRemotePlaylist(const QJsonObject &playlistObj, SmartChannel *outChannel,
                                            QString *outError) {
    if (!outChannel)
        return false;

    const QString title = playlistObj.value(QStringLiteral("title")).toString().trimmed();
    const QJsonArray itemsArr = playlistObj.value(QStringLiteral("items")).toArray();
    if (title.isEmpty() || itemsArr.isEmpty()) {
        if (outError)
            *outError = QStringLiteral("Remote playlist is missing title or playable items.");
        return false;
    }

    SmartChannel ch;
    const QString remoteId = playlistObj.value(QStringLiteral("id")).toString().trimmed();
    ch.id = remoteId.isEmpty() ? QStringLiteral("smart-community") : QStringLiteral("smart-") + remoteId;
    ch.communityId = remoteId;
    ch.communitySlug = playlistObj.value(QStringLiteral("slug")).toString().trimmed();
    ch.title = title;
    ch.subtitle = playlistObj.value(QStringLiteral("subtitle")).toString().trimmed();
    ch.description = playlistObj.value(QStringLiteral("description")).toString().trimmed();
    ch.genre = playlistObj.value(QStringLiteral("genre")).toString().trimmed();
    ch.mood = playlistObj.value(QStringLiteral("mood")).toString().trimmed();
    ch.curatorNote = playlistObj.value(QStringLiteral("curatorNote")).toString().trimmed();
    ch.featured = playlistObj.value(QStringLiteral("featured")).toBool(false);
    ch.featuredRank = playlistObj.value(QStringLiteral("featuredRank")).toInt(0);
    ch.query = ch.description;
    ch.folder = ch.genre.isEmpty() ? QStringLiteral("Community") : ch.genre;
    ch.playMode = QStringLiteral("sequential");

    for (const QJsonValue &tv : playlistObj.value(QStringLiteral("tags")).toArray()) {
        const QString t = tv.toString().trimmed();
        if (!t.isEmpty() && !ch.tags.contains(t))
            ch.tags.append(t);
    }

    QStringList connectors;
    for (const QJsonValue &v : itemsArr) {
        const QJsonObject row = v.toObject();
        const QString uri = row.value(QStringLiteral("sourceUri")).toString().trimmed();
        if (!PlaylistCodec::isSafeExternalUrl(uri, false))
            continue;
        MediaItem item;
        item.id = row.value(QStringLiteral("id")).toString().trimmed();
        if (item.id.isEmpty())
            item.id = QStringLiteral("trk-%1").arg(ch.items.size() + 1);
        item.title = row.value(QStringLiteral("title")).toString().trimmed();
        if (item.title.isEmpty())
            item.title = QStringLiteral("Track %1").arg(ch.items.size() + 1);
        item.creator = row.value(QStringLiteral("creator")).toString().trimmed();
        item.connector = row.value(QStringLiteral("connector")).toString().trimmed().toLower();
        if (item.connector.isEmpty())
            item.connector = QStringLiteral("youtube");
        item.sourceUri = uri;
        item.durationSec = qMax(0, row.value(QStringLiteral("durationSec")).toInt(0));
        const QString thumb = row.value(QStringLiteral("thumbnailUrl")).toString().trimmed();
        if (PlaylistCodec::isSafeExternalUrl(thumb, false))
            item.thumbnailUrl = thumb;
        if (!connectors.contains(item.connector))
            connectors.append(item.connector);
        ch.items.append(item);
        if (ch.items.size() >= PlaylistCodec::kMaxImportItems)
            break;
    }

    if (ch.items.isEmpty()) {
        if (outError)
            *outError = QStringLiteral("Remote playlist contained no safe public http(s) media URLs.");
        return false;
    }
    ch.connectors = connectors;
    *outChannel = ch;
    return true;
}

void PlaylistHubClient::searchPlaylistsAsync(const QString &query, const QString &tag, const QString &sort,
                                             int limit, JsonCallback cb) {
    searchPlaylistsAsync(query, tag, QString(), QString(), false, sort, limit, std::move(cb));
}

void PlaylistHubClient::searchPlaylistsAsync(const QString &query, const QString &tag, const QString &genre,
                                             const QString &mood, bool featuredOnly, const QString &sort,
                                             int limit, JsonCallback cb) {
    QUrl url(m_hubUrl + QStringLiteral("/v1/playlists"));
    QUrlQuery q;
    if (!query.trimmed().isEmpty())
        q.addQueryItem(QStringLiteral("q"), query.trimmed());
    if (!tag.trimmed().isEmpty())
        q.addQueryItem(QStringLiteral("tag"), tag.trimmed());
    if (!genre.trimmed().isEmpty())
        q.addQueryItem(QStringLiteral("genre"), genre.trimmed());
    if (!mood.trimmed().isEmpty())
        q.addQueryItem(QStringLiteral("mood"), mood.trimmed());
    if (featuredOnly)
        q.addQueryItem(QStringLiteral("featured"), QStringLiteral("1"));
    if (!sort.trimmed().isEmpty())
        q.addQueryItem(QStringLiteral("sort"), sort.trimmed());
    q.addQueryItem(QStringLiteral("limit"), QString::number(qBound(1, limit, 30)));
    url.setQuery(q);

    QNetworkReply *reply = m_nam.get(makeJsonRequest(url));
    connect(reply, &QNetworkReply::finished, this, [reply, cb = std::move(cb)]() mutable {
        finishJsonReply(reply, QStringLiteral("Search failed"), std::move(cb));
    });
}

void PlaylistHubClient::fetchPlaylistAsync(const QString &idOrSlug, bool recordImport, ImportCallback cb) {
    const QString cleanId = idOrSlug.trimmed();
    if (cleanId.isEmpty()) {
        cb(false, SmartChannel{}, QJsonObject{}, QStringLiteral("Missing playlist ID."));
        return;
    }

    const QString encoded = QString::fromUtf8(QUrl::toPercentEncoding(cleanId));
    const QString suffix = recordImport
                               ? QStringLiteral("/v1/playlists/") + encoded + QStringLiteral("/import")
                               : QStringLiteral("/v1/playlists/") + encoded;

    const QNetworkRequest req = makeJsonRequest(QUrl(m_hubUrl + suffix));
    QNetworkReply *reply = recordImport ? m_nam.post(req, QByteArray{}) : m_nam.get(req);
    connect(reply, &QNetworkReply::finished, this, [reply, cb = std::move(cb)]() mutable {
        const QByteArray raw = reply->readAll();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QString netErr = reply->error() == QNetworkReply::NoError ? QString() : reply->errorString();
        reply->deleteLater();

        const QJsonObject obj = QJsonDocument::fromJson(raw).object();
        if (!netErr.isEmpty() || status < 200 || status >= 300 || !obj.value(QStringLiteral("ok")).toBool()) {
            const QString msg = obj.value(QStringLiteral("message")).toString(
                obj.value(QStringLiteral("error")).toString(netErr.isEmpty() ? QStringLiteral("Fetch failed") : netErr));
            cb(false, SmartChannel{}, obj, msg);
            return;
        }

        const QJsonObject playlistObj = obj.value(QStringLiteral("playlist")).toObject();
        SmartChannel parsed;
        QString parseErr;
        if (!parseRemotePlaylist(playlistObj, &parsed, &parseErr)) {
            cb(false, SmartChannel{}, playlistObj, parseErr);
            return;
        }
        cb(true, parsed, playlistObj, QString());
    });
}

void PlaylistHubClient::publishPlaylistAsync(const SmartChannel &channel, const QString &authorHandle,
                                             const QString &description, const QStringList &tags,
                                             const QString &bearerToken, JsonCallback cb,
                                             const QString &deviceId, const QString &creatorDid) {
    const QJsonObject payload = buildPublishPayload(channel, authorHandle, description, tags);
    if (payload.value(QStringLiteral("items")).toArray().isEmpty()) {
        cb(false, QJsonObject{}, QStringLiteral("Playlist has no public http(s) media tracks to share."));
        return;
    }

    const QNetworkRequest req =
        makeJsonRequest(QUrl(m_hubUrl + QStringLiteral("/v1/playlists")), bearerToken, deviceId, creatorDid);
    QNetworkReply *reply = m_nam.post(req, QJsonDocument(payload).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [reply, cb = std::move(cb)]() mutable {
        finishJsonReply(reply, QStringLiteral("Publish failed"), std::move(cb));
    });
}

void PlaylistHubClient::ratePlaylistAsync(const QString &idOrSlug, int score, const QString &bearerToken,
                                          const QString &deviceId, const QString &creatorDid, JsonCallback cb) {
    const QString cleanId = idOrSlug.trimmed();
    if (cleanId.isEmpty() || score < 1 || score > 5) {
        cb(false, QJsonObject{}, QStringLiteral("Provide a playlist ID and a rating from 1 to 5."));
        return;
    }
    const QString encoded = QString::fromUtf8(QUrl::toPercentEncoding(cleanId));
    const QNetworkRequest req = makeJsonRequest(
        QUrl(m_hubUrl + QStringLiteral("/v1/playlists/") + encoded + QStringLiteral("/rate")),
        bearerToken, deviceId, creatorDid);
    QJsonObject body;
    body.insert(QStringLiteral("score"), score);
    QNetworkReply *reply = m_nam.post(req, QJsonDocument(body).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [reply, cb = std::move(cb)]() mutable {
        finishJsonReply(reply, QStringLiteral("Rating failed"), std::move(cb));
    });
}

void PlaylistHubClient::fetchCommentsAsync(const QString &idOrSlug, int limit, JsonCallback cb) {
    const QString cleanId = idOrSlug.trimmed();
    if (cleanId.isEmpty()) {
        cb(false, QJsonObject{}, QStringLiteral("Missing playlist ID."));
        return;
    }
    const QString encoded = QString::fromUtf8(QUrl::toPercentEncoding(cleanId));
    QUrl url(m_hubUrl + QStringLiteral("/v1/playlists/") + encoded + QStringLiteral("/comments"));
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("limit"), QString::number(qBound(1, limit, 50)));
    url.setQuery(q);

    QNetworkReply *reply = m_nam.get(makeJsonRequest(url));
    connect(reply, &QNetworkReply::finished, this, [reply, cb = std::move(cb)]() mutable {
        finishJsonReply(reply, QStringLiteral("Could not load comments"), std::move(cb));
    });
}

void PlaylistHubClient::postCommentAsync(const QString &idOrSlug, const QString &body, const QString &authorHandle,
                                         const QString &bearerToken, const QString &deviceId,
                                         const QString &creatorDid, JsonCallback cb) {
    const QString cleanId = idOrSlug.trimmed();
    const QString cleanBody = body.trimmed();
    if (cleanId.isEmpty() || cleanBody.size() < 2) {
        cb(false, QJsonObject{}, QStringLiteral("Comment must be at least 2 characters."));
        return;
    }
    const QString encoded = QString::fromUtf8(QUrl::toPercentEncoding(cleanId));
    const QNetworkRequest req = makeJsonRequest(
        QUrl(m_hubUrl + QStringLiteral("/v1/playlists/") + encoded + QStringLiteral("/comments")),
        bearerToken, deviceId, creatorDid);
    QJsonObject payload;
    payload.insert(QStringLiteral("body"), cleanBody);
    if (!authorHandle.trimmed().isEmpty())
        payload.insert(QStringLiteral("authorHandle"), authorHandle.trimmed());
    QNetworkReply *reply = m_nam.post(req, QJsonDocument(payload).toJson(QJsonDocument::Compact));
    connect(reply, &QNetworkReply::finished, this, [reply, cb = std::move(cb)]() mutable {
        finishJsonReply(reply, QStringLiteral("Could not post comment"), std::move(cb));
    });
}

void PlaylistHubClient::monitorFeedAsync(const QString &sinceIso, const QStringList &tags, int limit,
                                         JsonCallback cb) {
    QUrl url(m_hubUrl + QStringLiteral("/v1/feed"));
    QUrlQuery q;
    if (!sinceIso.trimmed().isEmpty())
        q.addQueryItem(QStringLiteral("since"), sinceIso.trimmed());
    if (!tags.isEmpty())
        q.addQueryItem(QStringLiteral("tags"), tags.join(QLatin1Char(',')));
    q.addQueryItem(QStringLiteral("limit"), QString::number(qBound(1, limit, 30)));
    url.setQuery(q);

    QNetworkReply *reply = m_nam.get(makeJsonRequest(url));
    connect(reply, &QNetworkReply::finished, this, [reply, cb = std::move(cb)]() mutable {
        finishJsonReply(reply, QStringLiteral("Monitor feed failed"), std::move(cb));
    });
}

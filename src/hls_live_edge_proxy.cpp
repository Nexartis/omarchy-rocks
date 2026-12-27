#include "hls_live_edge_proxy.h"

#include <QDateTime>
#include <QHostAddress>
#include <QHostInfo>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QTcpSocket>
#include <QTimer>
#include <limits>
#include <memory>

#include "ocme_directory_client.h"
#include "platform/fs_util.h"

namespace {

constexpr int kMaxRequestBytes = 16 * 1024;
constexpr qint64 kMaxManifestBytes = 2 * 1024 * 1024;
constexpr int kUpstreamTimeoutMs = 8000;
constexpr int kSocketIdleTimeoutMs = 5000;
constexpr int kMaxConcurrentSockets = 32;
constexpr int kMaxRegisteredSlots = 64;
constexpr int kMaxRegisteredVariants = 512;
constexpr int kMaxVariantsPerManifest = 64;
constexpr int kMaxWarmCacheEntries = 16;
constexpr qint64 kWarmManifestTtlMs = 4500;
constexpr int kWarmTimeoutMs = 5000;
constexpr int kMaxRedirects = 3;
constexpr const char *kProxyUserAgent = "OmarchyRocks/2.4.1 (Omarchy Linux; +https://omarchyrocks.com)";

QByteArray generateTokenHex() {
    QByteArray raw(32, Qt::Uninitialized);
    QRandomGenerator *rng = QRandomGenerator::system();
    for (int i = 0; i < raw.size(); i += 4) {
        const quint32 v = rng->generate();
        raw[i] = static_cast<char>((v >> 24) & 0xFF);
        raw[i + 1] = static_cast<char>((v >> 16) & 0xFF);
        raw[i + 2] = static_cast<char>((v >> 8) & 0xFF);
        raw[i + 3] = static_cast<char>(v & 0xFF);
    }
    return raw.toHex();
}

bool isStrictLoopbackHostHeader(const QString &hostHeader, quint16 expectedPort) {
    const QString h = hostHeader.trimmed().toLower();
    if (h.isEmpty() || expectedPort == 0)
        return false;
    return h == QStringLiteral("127.0.0.1:%1").arg(expectedPort)
           || h == QStringLiteral("localhost:%1").arg(expectedPort)
           || h == QStringLiteral("[::1]:%1").arg(expectedPort);
}

bool isLoopbackLiteralHost(const QString &host) {
    QString h = host.trimmed().toLower();
    while (h.endsWith(QLatin1Char('.')))
        h.chop(1);
    if (h.startsWith(QLatin1Char('[')) && h.endsWith(QLatin1Char(']')))
        h = h.mid(1, h.size() - 2);
    if (const qsizetype pct = h.indexOf(QLatin1Char('%')); pct >= 0)
        h = h.left(pct);
    return h == QStringLiteral("127.0.0.1") || h == QStringLiteral("localhost") || h == QStringLiteral("::1");
}

bool isShorthandOrNumericIpv4Host(const QString &host) {
    // Reject decimal/octal/hex single-integer or 2/3-part shorthand IPv4 hosts like `127.1`, `2130706433`, `0x7f000001`.
    static const QRegularExpression allNumLabels(QStringLiteral(R"(^(?:0x[0-9a-f]+|0[0-7]*|[0-9]+)(?:\.(?:0x[0-9a-f]+|0[0-7]*|[0-9]+)){0,3}$)"),
                                                 QRegularExpression::CaseInsensitiveOption);
    return allNumLabels.match(host).hasMatch();
}

// Rewrites ALL `*URI="..."` attributes inside an HLS tag (e.g. `URI=`, `SERVER-URI=`,
// `KEY-URI=`). Returns empty string if the tag contains any unsafe, unquoted, empty, or
// whitespace-only URI attribute.
QString rewriteUriAttributeSafe(const QString &tagLine, const QUrl &baseUrl, bool allowLoopbackTargets,
                                const std::function<QUrl(const QUrl &)> &mapUrl) {
    static const QRegularExpression badUriRe(
        QStringLiteral(R"re((?:^|[:, \t])[A-Z0-9-]*URI\s*=\s*(?:""|"\s*"|[^"\s]))re"),
        QRegularExpression::CaseInsensitiveOption);
    if (badUriRe.match(tagLine).hasMatch())
        return {};

    static const QRegularExpression uriAttrRe(
        QStringLiteral(R"re((^|[:, \t])([A-Z0-9-]*URI)\s*=\s*"([^"]+)")re"),
        QRegularExpression::CaseInsensitiveOption);
    QRegularExpressionMatchIterator it = uriAttrRe.globalMatch(tagLine);
    if (!it.hasNext())
        return tagLine;

    QString out;
    out.reserve(tagLine.size() + 64);
    qsizetype lastPos = 0;
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        const QString rawVal = m.captured(3).trimmed();
        if (rawVal.isEmpty())
            return {};
        const QUrl resolved = baseUrl.resolved(QUrl(rawVal));
        if (!HlsLiveEdgeProxy::isAllowedUpstreamUrl(resolved, allowLoopbackTargets))
            return {};
        const QUrl mapped = mapUrl ? mapUrl(resolved) : resolved;
        out.append(tagLine.mid(lastPos, m.capturedStart(0) - lastPos));
        out.append(m.captured(1));
        out.append(m.captured(2));
        out.append(QStringLiteral("=\"%1\"").arg(mapped.toString(QUrl::FullyEncoded)));
        lastPos = m.capturedEnd(0);
    }
    out.append(tagLine.mid(lastPos));
    return out;
}

QString extractKeyFormat(const QString &keyTagLine) {
    static const QRegularExpression kfRe(QStringLiteral(R"re(KEYFORMAT="([^"]*)")re"));
    const QRegularExpressionMatch m = kfRe.match(keyTagLine);
    return m.hasMatch() ? m.captured(1) : QStringLiteral("identity");
}

qint64 safeAddNonNegative(qint64 a, qint64 b) {
    if (a < 0)
        a = 0;
    if (b <= 0)
        return a;
    if (a > std::numeric_limits<qint64>::max() - b)
        return std::numeric_limits<qint64>::max();
    return a + b;
}

} // namespace

HlsLiveEdgeProxy::HlsLiveEdgeProxy(QObject *parent)
    : QObject(parent),
      m_token(generateTokenHex()) {
    connect(&m_server, &QTcpServer::newConnection, this, &HlsLiveEdgeProxy::handleNewConnection);
}

HlsLiveEdgeProxy::~HlsLiveEdgeProxy() {
    stop();
}

bool HlsLiveEdgeProxy::ensureStarted() {
    if (m_server.isListening())
        return true;
    return m_server.listen(QHostAddress::LocalHost, 0);
}

void HlsLiveEdgeProxy::stop() {
    ++m_generation;
    if (m_server.isListening())
        m_server.close();
    const QList<QNetworkReply *> replies = m_activeReplies.values();
    m_activeReplies.clear();
    for (QNetworkReply *reply : replies) {
        if (reply) {
            reply->disconnect(this);
            reply->abort();
            reply->deleteLater();
        }
    }
    const QList<QTcpSocket *> sockets = m_activeSockets.values();
    m_activeSockets.clear();
    for (QTcpSocket *sock : sockets) {
        if (sock) {
            sock->disconnect(this);
            sock->abort();
            sock->deleteLater();
        }
    }
    m_slots.clear();
    m_slotOrder.clear();
    m_slotVariants.clear();
    m_variants.clear();
    m_variantUrlToId.clear();
    m_variantOrder.clear();
    m_warmCache.clear();
    m_warmOrder.clear();
    m_warmInFlight.clear();
}

bool HlsLiveEdgeProxy::isRunning() const {
    return m_server.isListening();
}

quint16 HlsLiveEdgeProxy::port() const {
    return m_server.serverPort();
}

bool HlsLiveEdgeProxy::isValidSlotId(const QString &slotId) {
    if (slotId.isEmpty() || slotId.size() > 64 || slotId.endsWith(QStringLiteral(".m3u8"), Qt::CaseInsensitive))
        return false;
    if (slotId == QStringLiteral(".") || slotId == QStringLiteral("..") || slotId.contains(QStringLiteral("..")))
        return false;
    static const QRegularExpression re(QStringLiteral("^[A-Za-z0-9._-]{1,64}$"));
    return re.match(slotId).hasMatch();
}

bool HlsLiveEdgeProxy::isPrivateOrLoopbackHost(const QString &host) {
    QString h = host.trimmed().toLower();
    while (h.endsWith(QLatin1Char('.')))
        h.chop(1);
    if (h.startsWith(QLatin1Char('[')) && h.endsWith(QLatin1Char(']')))
        h = h.mid(1, h.size() - 2);
    if (const qsizetype pct = h.indexOf(QLatin1Char('%')); pct >= 0)
        h = h.left(pct);
    if (h.isEmpty())
        return true;

    // Canonicalize to ACE ASCII first so IDNA dot equivalents cannot bypass suffix/IP checks.
    const QByteArray ace = QUrl::toAce(h);
    if (ace.isEmpty())
        return true;
    QString canonical = QString::fromLatin1(ace).toLower();
    while (canonical.endsWith(QLatin1Char('.')))
        canonical.chop(1);
    if (canonical.isEmpty() || !canonical.contains(QLatin1Char('.')) || canonical == QStringLiteral("localhost")
        || canonical.endsWith(QStringLiteral(".localhost")) || canonical.endsWith(QStringLiteral(".local"))
        || canonical.endsWith(QStringLiteral(".internal")) || canonical.endsWith(QStringLiteral(".localdomain"))
        || canonical.endsWith(QStringLiteral(".arpa")) || canonical == QStringLiteral("metadata.goog")
        || canonical.endsWith(QStringLiteral(".metadata.goog")) || canonical == QStringLiteral("instance-data")
        || canonical.endsWith(QStringLiteral(".instance-data")) || canonical.endsWith(QStringLiteral(".nip.io"))
        || canonical.endsWith(QStringLiteral(".sslip.io")) || canonical.endsWith(QStringLiteral(".localtest.me"))) {
        return true;
    }

    QHostAddress addr;
    if (addr.setAddress(canonical) || addr.setAddress(h)) {
        return !OcmeDirectoryClient::isGlobalIpAddress(addr);
    }

    if (isShorthandOrNumericIpv4Host(canonical))
        return true;

    const QStringList labels = canonical.split(QLatin1Char('.'));
    for (const QString &label : labels) {
        if (label.isEmpty() || label.startsWith(QStringLiteral("xn--")))
            return true;
    }
    return false;
}

bool HlsLiveEdgeProxy::isAllowedUpstreamUrl(const QUrl &url, bool allowLoopback) {
    if (!url.isValid() || url.isRelative() || !url.userInfo().isEmpty() || !url.userName().isEmpty()
        || !url.password().isEmpty() || url.authority().contains(QLatin1Char('@'))) {
        return false;
    }
    const QString host = url.host();
    if (host.isEmpty())
        return false;
    const QString scheme = url.scheme().toLower();
    if (scheme == QStringLiteral("https")) {
        const int port = url.port(-1);
        if (isPrivateOrLoopbackHost(host))
            return allowLoopback && isLoopbackLiteralHost(host);
        return port == -1 || port == 443;
    }
    if (allowLoopback && scheme == QStringLiteral("http") && isLoopbackLiteralHost(host))
        return true;
    return false;
}

bool HlsLiveEdgeProxy::isLikelyHlsUrl(const QUrl &url) {
    if (!isAllowedUpstreamUrl(url, /*allowLoopback=*/true))
        return false;
    const QString path = url.path().toLower();
    static const QStringList kNonHlsExts = {
        QStringLiteral(".mp4"),  QStringLiteral(".m4s"),  QStringLiteral(".m4v"),
        QStringLiteral(".ts"),   QStringLiteral(".mkv"),  QStringLiteral(".webm"),
        QStringLiteral(".mov"),  QStringLiteral(".mp3"),  QStringLiteral(".flac"),
        QStringLiteral(".ogg"),  QStringLiteral(".wav"),  QStringLiteral(".aac"),
    };
    for (const QString &ext : kNonHlsExts) {
        if (path.endsWith(ext))
            return false;
    }
    return path.endsWith(QStringLiteral(".m3u8")) || path.endsWith(QStringLiteral(".m3u"))
           || path.contains(QStringLiteral("playlist.m3u8"))
           || path.contains(QStringLiteral("master.m3u8"));
}

QUrl HlsLiveEdgeProxy::registerStream(const QString &slotId, const QUrl &upstreamUrl, bool allowLoopback) {
    const QString cleanSlot = slotId.trimmed();
    if (!isValidSlotId(cleanSlot) || !isAllowedUpstreamUrl(upstreamUrl, allowLoopback))
        return QUrl();
    if (!ensureStarted())
        return QUrl();

    const bool loopbackEntry = allowLoopback && isLoopbackLiteralHost(upstreamUrl.host());
    quint64 rev = 0;
    if (const auto existing = m_slots.constFind(cleanSlot); existing != m_slots.constEnd()) {
        if (existing->url == upstreamUrl && existing->allowLoopback == loopbackEntry)
            rev = existing->revision;
    } else {
        while (m_slots.size() >= kMaxRegisteredSlots && !m_slotOrder.isEmpty()) {
            const QString evict = m_slotOrder.dequeue();
            m_slots.remove(evict);
            m_slotVariants.remove(evict);
        }
        m_slotOrder.enqueue(cleanSlot);
    }
    if (rev == 0)
        rev = ++m_nextSlotRevision;
    m_slots.insert(cleanSlot, UpstreamEntry{upstreamUrl, loopbackEntry, rev, QString(), -1});
    return QUrl(QStringLiteral("http://127.0.0.1:%1/hls/%2/slot/%3.m3u8")
                    .arg(m_server.serverPort())
                    .arg(QString::fromLatin1(m_token), cleanSlot));
}

void HlsLiveEdgeProxy::clearSlot(const QString &slotId) {
    const QString clean = slotId.trimmed();
    m_slots.remove(clean);
    m_slotVariants.remove(clean);
}

QString HlsLiveEdgeProxy::registerVariantUrl(const QUrl &variantUrl, bool allowLoopback,
                                             const QString &parentSlotId, int variantIndex,
                                             quint64 slotRevision) {
    const QString key = variantUrl.toString(QUrl::FullyEncoded);
    if (!parentSlotId.isEmpty() && variantIndex >= 0) {
        QList<QString> &slotVars = m_slotVariants[parentSlotId];
        if (variantIndex < slotVars.size()) {
            const QString existingId = slotVars.at(variantIndex);
            if (auto it = m_variants.find(existingId); it != m_variants.end()) {
                const QString oldKey = it->url.toString(QUrl::FullyEncoded);
                if (m_variantUrlToId.value(oldKey) == existingId)
                    m_variantUrlToId.remove(oldKey);
                *it = UpstreamEntry{variantUrl, allowLoopback, slotRevision, parentSlotId, variantIndex};
                return existingId;
            }
        }
        while (m_variants.size() >= kMaxRegisteredVariants && !m_variantOrder.isEmpty()) {
            const QString oldestId = m_variantOrder.dequeue();
            if (auto it = m_variants.find(oldestId); it != m_variants.end()) {
                const QString oldKey = it->url.toString(QUrl::FullyEncoded);
                if (m_variantUrlToId.value(oldKey) == oldestId)
                    m_variantUrlToId.remove(oldKey);
                m_variants.erase(it);
            }
        }
        const QString id = QStringLiteral("v%1").arg(++m_nextVariantSeq);
        m_variants.insert(id, UpstreamEntry{variantUrl, allowLoopback, slotRevision, parentSlotId, variantIndex});
        m_variantOrder.enqueue(id);
        while (slotVars.size() < variantIndex)
            slotVars.append(QString());
        if (variantIndex == slotVars.size())
            slotVars.append(id);
        else
            slotVars[variantIndex] = id;
        return id;
    }

    auto existing = m_variantUrlToId.constFind(key);
    if (existing != m_variantUrlToId.constEnd())
        return existing.value();
    // Bounded FIFO eviction: evict only the single oldest entry, never wipe active variants.
    while (m_variants.size() >= kMaxRegisteredVariants && !m_variantOrder.isEmpty()) {
        const QString oldestId = m_variantOrder.dequeue();
        if (auto it = m_variants.find(oldestId); it != m_variants.end()) {
            const QString oldKey = it->url.toString(QUrl::FullyEncoded);
            if (m_variantUrlToId.value(oldKey) == oldestId)
                m_variantUrlToId.remove(oldKey);
            m_variants.erase(it);
        }
    }
    const QString id = QStringLiteral("v%1").arg(++m_nextVariantSeq);
    m_variants.insert(id, UpstreamEntry{variantUrl, allowLoopback, 0, QString(), -1});
    m_variantUrlToId.insert(key, id);
    m_variantOrder.enqueue(id);
    return id;
}

QByteArray HlsLiveEdgeProxy::rewritePlaylist(const QByteArray &rawManifest, const QUrl &upstreamUrl,
                                             const std::function<QUrl(const QUrl &)> &registerVariant,
                                             int liveEdgeSegments, bool allowLoopbackTargets) {
    const QString text = QString::fromUtf8(rawManifest);
    const QStringList rawLines = text.split(QLatin1Char('\n'));
    QStringList lines;
    lines.reserve(rawLines.size());
    for (QString ln : rawLines) {
        if (ln.endsWith(QLatin1Char('\r')))
            ln.chop(1);
        const QString trimmed = ln.trimmed();
        if (!trimmed.isEmpty())
            lines.append(trimmed);
    }
    if (lines.isEmpty() || !lines.first().startsWith(QStringLiteral("#EXTM3U")))
        return rawManifest;

    bool isMaster = false;
    bool hasEndList = false;
    bool hasRelativeByteRange = false;
    for (const QString &ln : lines) {
        if (ln.startsWith(QStringLiteral("#EXT-X-STREAM-INF:"))
            || ln.startsWith(QStringLiteral("#EXT-X-I-FRAME-STREAM-INF:"))) {
            isMaster = true;
        } else if (ln == QStringLiteral("#EXT-X-ENDLIST")) {
            hasEndList = true;
        } else if (ln.startsWith(QStringLiteral("#EXT-X-BYTERANGE:")) && !ln.contains(QLatin1Char('@'))) {
            hasRelativeByteRange = true;
        }
    }

    // 1. Master playlist: rewrite validated variant playlists to route back through the local proxy.
    if (isMaster) {
        QStringList out;
        out.reserve(lines.size());
        QString pendingStreamInf;
        int registeredCount = 0;
        for (const QString &ln : lines) {
            if (ln.startsWith(QStringLiteral("#EXT-X-STREAM-INF:"))) {
                pendingStreamInf = ln;
            } else if (ln.startsWith(QStringLiteral("#EXT-X-MEDIA:"))) {
                pendingStreamInf.clear();
                const QString rewritten = rewriteUriAttributeSafe(
                    ln, upstreamUrl, allowLoopbackTargets,
                    [&registerVariant, &registeredCount, allowLoopbackTargets](const QUrl &u) {
                        if (registerVariant && registeredCount < kMaxVariantsPerManifest
                            && isAllowedUpstreamUrl(u, allowLoopbackTargets)) {
                            ++registeredCount;
                            return registerVariant(u);
                        }
                        return u;
                    });
                if (!rewritten.isEmpty())
                    out.append(rewritten);
            } else if (ln.startsWith(QStringLiteral("#EXT-X-I-FRAME-STREAM-INF:"))) {
                pendingStreamInf.clear();
                const QString rewritten = rewriteUriAttributeSafe(
                    ln, upstreamUrl, allowLoopbackTargets, [](const QUrl &u) { return u; });
                if (!rewritten.isEmpty())
                    out.append(rewritten);
            } else if (ln.startsWith(QLatin1Char('#'))) {
                pendingStreamInf.clear();
                const QString rewritten = rewriteUriAttributeSafe(
                    ln, upstreamUrl, allowLoopbackTargets, [](const QUrl &u) { return u; });
                if (!rewritten.isEmpty())
                    out.append(rewritten);
            } else if (!pendingStreamInf.isEmpty()) {
                const QUrl resolved = upstreamUrl.resolved(QUrl(ln));
                if (isAllowedUpstreamUrl(resolved, allowLoopbackTargets)) {
                    out.append(pendingStreamInf);
                    if (registerVariant && registeredCount < kMaxVariantsPerManifest) {
                        ++registeredCount;
                        out.append(registerVariant(resolved).toString(QUrl::FullyEncoded));
                    } else {
                        out.append(resolved.toString(QUrl::FullyEncoded));
                    }
                }
                pendingStreamInf.clear();
            }
        }
        return (out.join(QLatin1Char('\n')) + QLatin1Char('\n')).toUtf8();
    }

    // 2. Media playlist: parse header tags and per-segment entries.
    struct SegmentEntry {
        QStringList tags;
        QString uri;
        bool hadDiscontinuity = false;
        QHash<QString, QString> activeKeysByFormat;
        QString activeMapTag;
    };

    QStringList headerLines;
    QStringList trailingLines;
    QList<SegmentEntry> segments;

    bool hasMediaSequence = false;
    qint64 mediaSequence = 0;
    bool hasDiscontSequence = false;
    qint64 discontSequence = 0;

    QStringList pendingSegTags;
    bool pendingDiscontinuity = false;
    QHash<QString, QString> currentKeysByFormat;
    QString currentMapTag;
    bool seenSegment = false;

    for (const QString &ln : lines) {
        if (ln.startsWith(QStringLiteral("#EXT-X-MEDIA-SEQUENCE:"))) {
            bool ok = false;
            const qint64 v = ln.mid(22).trimmed().toLongLong(&ok);
            if (ok && v >= 0) {
                mediaSequence = v;
                hasMediaSequence = true;
            }
            if (!seenSegment)
                headerLines.append(QStringLiteral("__MEDIA_SEQ__"));
            continue;
        }
        if (ln.startsWith(QStringLiteral("#EXT-X-DISCONTINUITY-SEQUENCE:"))) {
            bool ok = false;
            const qint64 v = ln.mid(30).trimmed().toLongLong(&ok);
            if (ok && v >= 0) {
                discontSequence = v;
                hasDiscontSequence = true;
            }
            if (!seenSegment)
                headerLines.append(QStringLiteral("__DISCONT_SEQ__"));
            continue;
        }
        if (ln == QStringLiteral("#EXT-X-ENDLIST")) {
            trailingLines.append(ln);
            continue;
        }
        if (ln.startsWith(QStringLiteral("#EXT-X-KEY:"))) {
            const QString rewritten = rewriteUriAttributeSafe(
                ln, upstreamUrl, allowLoopbackTargets, [](const QUrl &u) { return u; });
            if (!rewritten.isEmpty()) {
                currentKeysByFormat.insert(extractKeyFormat(rewritten), rewritten);
                pendingSegTags.append(rewritten);
            }
            continue;
        }
        if (ln.startsWith(QStringLiteral("#EXT-X-MAP:"))) {
            const QString rewritten = rewriteUriAttributeSafe(
                ln, upstreamUrl, allowLoopbackTargets, [](const QUrl &u) { return u; });
            if (!rewritten.isEmpty()) {
                currentMapTag = rewritten;
                pendingSegTags.append(rewritten);
            }
            continue;
        }
        if (ln.startsWith(QStringLiteral("#EXTINF:"))
            || ln.startsWith(QStringLiteral("#EXT-X-PROGRAM-DATE-TIME:"))
            || ln.startsWith(QStringLiteral("#EXT-X-BYTERANGE:"))
            || ln.startsWith(QStringLiteral("#EXT-X-BITRATE:"))
            || ln.startsWith(QStringLiteral("#EXT-X-GAP"))
            || ln == QStringLiteral("#EXT-X-DISCONTINUITY")) {
            if (ln == QStringLiteral("#EXT-X-DISCONTINUITY"))
                pendingDiscontinuity = true;
            pendingSegTags.append(ln);
            continue;
        }
        if (ln.startsWith(QLatin1Char('#'))) {
            const QString safeTag = rewriteUriAttributeSafe(
                ln, upstreamUrl, allowLoopbackTargets, [](const QUrl &u) { return u; });
            if (safeTag.isEmpty())
                continue;
            if (!seenSegment)
                headerLines.append(safeTag);
            else
                pendingSegTags.append(safeTag);
            continue;
        }

        // Segment URI line: validate against SSRF / scheme policy and resolve directly upstream.
        seenSegment = true;
        const QUrl resolved = upstreamUrl.resolved(QUrl(ln));
        if (isAllowedUpstreamUrl(resolved, allowLoopbackTargets)) {
            SegmentEntry entry;
            entry.tags = pendingSegTags;
            entry.uri = resolved.toString(QUrl::FullyEncoded);
            entry.hadDiscontinuity = pendingDiscontinuity;
            entry.activeKeysByFormat = currentKeysByFormat;
            entry.activeMapTag = currentMapTag;
            segments.append(entry);
        }
        pendingSegTags.clear();
        pendingDiscontinuity = false;
    }

    const int keepCount = qMax(1, liveEdgeSegments);
    // Do not trim playlists using relative #EXT-X-BYTERANGE without @offset (RFC 8216 offset chain).
    const int dropCount = (!hasEndList && !hasRelativeByteRange && segments.size() > keepCount)
                              ? (static_cast<int>(segments.size()) - keepCount)
                              : 0;

    qint64 droppedDisconts = 0;
    QHash<QString, QString> carriedKeysByFormat;
    QString carriedMapTag;
    for (int i = 0; i < dropCount; ++i) {
        if (segments.at(i).hadDiscontinuity)
            ++droppedDisconts;
        if (!segments.at(i).activeKeysByFormat.isEmpty())
            carriedKeysByFormat = segments.at(i).activeKeysByFormat;
        if (!segments.at(i).activeMapTag.isEmpty())
            carriedMapTag = segments.at(i).activeMapTag;
    }

    const qint64 finalMediaSeq = safeAddNonNegative(mediaSequence, dropCount);
    const qint64 finalDiscontSeq = safeAddNonNegative(discontSequence, droppedDisconts);

    QStringList out;
    out.reserve(lines.size() + 6);
    bool emittedMediaSeq = false;
    bool emittedDiscontSeq = false;
    for (const QString &h : headerLines) {
        if (h == QStringLiteral("__MEDIA_SEQ__")) {
            out.append(QStringLiteral("#EXT-X-MEDIA-SEQUENCE:%1").arg(finalMediaSeq));
            emittedMediaSeq = true;
        } else if (h == QStringLiteral("__DISCONT_SEQ__")) {
            out.append(QStringLiteral("#EXT-X-DISCONTINUITY-SEQUENCE:%1").arg(finalDiscontSeq));
            emittedDiscontSeq = true;
        } else {
            out.append(h);
        }
    }
    if (!emittedMediaSeq && (hasMediaSequence || dropCount > 0))
        out.append(QStringLiteral("#EXT-X-MEDIA-SEQUENCE:%1").arg(finalMediaSeq));
    if (!emittedDiscontSeq && (hasDiscontSequence || droppedDisconts > 0))
        out.append(QStringLiteral("#EXT-X-DISCONTINUITY-SEQUENCE:%1").arg(finalDiscontSeq));

    if (dropCount > 0 && dropCount < segments.size()) {
        const SegmentEntry &firstKept = segments.at(dropCount);
        QSet<QString> firstKeyFormats;
        bool hasMap = false;
        for (const QString &t : firstKept.tags) {
            if (t.startsWith(QStringLiteral("#EXT-X-KEY:")))
                firstKeyFormats.insert(extractKeyFormat(t));
            else if (t.startsWith(QStringLiteral("#EXT-X-MAP:")))
                hasMap = true;
        }
        for (auto it = carriedKeysByFormat.constBegin(); it != carriedKeysByFormat.constEnd(); ++it) {
            if (!firstKeyFormats.contains(it.key()))
                out.append(it.value());
        }
        if (!carriedMapTag.isEmpty() && !hasMap)
            out.append(carriedMapTag);
    }

    for (int i = dropCount; i < segments.size(); ++i) {
        out.append(segments.at(i).tags);
        out.append(segments.at(i).uri);
    }
    out.append(trailingLines);
    return (out.join(QLatin1Char('\n')) + QLatin1Char('\n')).toUtf8();
}

void HlsLiveEdgeProxy::handleNewConnection() {
    while (QTcpSocket *socket = m_server.nextPendingConnection()) {
        if (m_activeSockets.size() >= kMaxConcurrentSockets) {
            sendResponse(socket, 503, "Service Unavailable", "text/plain", "too many connections\n");
            socket->deleteLater();
            continue;
        }
        m_activeSockets.insert(socket);
        auto buffer = std::make_shared<QByteArray>();
        auto handled = std::make_shared<bool>(false);
        auto *idleTimer = new QTimer(socket);
        idleTimer->setSingleShot(true);
        idleTimer->setInterval(kSocketIdleTimeoutMs);
        connect(idleTimer, &QTimer::timeout, socket, [this, socket, handled] {
            if (!*handled) {
                *handled = true;
                sendResponse(socket, 408, "Request Timeout", "text/plain", "request timeout\n");
            } else {
                socket->abort();
            }
        });
        idleTimer->start();

        connect(socket, &QTcpSocket::disconnected, this, [this, socket] {
            m_activeSockets.remove(socket);
            socket->deleteLater();
        });
        connect(socket, &QTcpSocket::readyRead, this, [this, socket, buffer, handled, idleTimer] {
            if (*handled)
                return;
            buffer->append(socket->read(kMaxRequestBytes - buffer->size()));
            if (buffer->size() >= kMaxRequestBytes && !buffer->contains("\r\n\r\n")) {
                *handled = true;
                idleTimer->stop();
                sendResponse(socket, 431, "Request Header Fields Too Large", "text/plain", "headers too large\n");
                return;
            }
            if (buffer->contains("\r\n\r\n")) {
                *handled = true;
                idleTimer->stop();
                handleHttpRequest(socket, *buffer);
            }
        });
    }
}

void HlsLiveEdgeProxy::handleHttpRequest(QTcpSocket *socket, const QByteArray &rawRequest) {
    const int hdrEnd = rawRequest.indexOf("\r\n\r\n");
    const QList<QByteArray> headerLines = rawRequest.left(hdrEnd).split('\n');
    if (headerLines.isEmpty()) {
        sendResponse(socket, 400, "Bad Request", "text/plain", "malformed request\n");
        return;
    }

    const QByteArray requestLine = headerLines.first().trimmed();
    const QList<QByteArray> reqParts = requestLine.split(' ');
    if (reqParts.size() != 3 || (reqParts.at(2) != "HTTP/1.1" && reqParts.at(2) != "HTTP/1.0")) {
        sendResponse(socket, 400, "Bad Request", "text/plain", "malformed request line\n");
        return;
    }

    const QByteArray method = reqParts.at(0);
    if (method != "GET" && method != "HEAD") {
        sendResponse(socket, 405, "Method Not Allowed", "text/plain", "method not allowed\n");
        return;
    }
    const bool headOnly = (method == "HEAD");

    QString hostHeader;
    int hostCount = 0;
    bool hasOriginHeader = false;
    bool hasBadFraming = false;
    for (int i = 1; i < headerLines.size(); ++i) {
        const QByteArray ln = headerLines.at(i).trimmed();
        if (ln.isEmpty())
            continue;
        const int colon = ln.indexOf(':');
        if (colon <= 0) {
            hasBadFraming = true;
            break;
        }
        const QByteArray name = ln.left(colon).trimmed().toLower();
        const QByteArray val = ln.mid(colon + 1).trimmed();
        if (name == "host") {
            ++hostCount;
            hostHeader = QString::fromLatin1(val);
        } else if (name == "origin") {
            hasOriginHeader = true;
        } else if (name == "transfer-encoding") {
            hasBadFraming = true;
        } else if (name == "content-length") {
            bool ok = false;
            const qint64 cl = val.toLongLong(&ok);
            if (!ok || cl != 0)
                hasBadFraming = true;
        }
    }

    if (hasBadFraming || hostCount != 1) {
        sendResponse(socket, 400, "Bad Request", "text/plain", "invalid headers\n", headOnly);
        return;
    }

    // Strict CSRF & DNS-rebinding guards matching McpLoopbackServer.
    if (hasOriginHeader || !isStrictLoopbackHostHeader(hostHeader, m_server.serverPort())) {
        sendResponse(socket, 403, "Forbidden", "text/plain", "forbidden\n", headOnly);
        return;
    }

    const QString path = QString::fromUtf8(reqParts.at(1)).section(QLatin1Char('?'), 0, 0);
    // Expected: /hls/<token>/slot/<slotId>.m3u8 OR /hls/<token>/variant/<varId>.m3u8
    const QStringList segs = path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (segs.size() != 4 || segs.at(0) != QStringLiteral("hls")) {
        sendResponse(socket, 404, "Not Found", "text/plain", "not found\n", headOnly);
        return;
    }
    if (!omarchy::fs::constantTimeEquals(segs.at(1).toLatin1(), m_token)) {
        sendResponse(socket, 403, "Forbidden", "text/plain", "forbidden\n", headOnly);
        return;
    }

    const QString kind = segs.at(2);
    QString id = segs.at(3);
    if (id.endsWith(QStringLiteral(".m3u8")))
        id.chop(5);

    UpstreamEntry entry;
    QString slotId;
    quint64 slotRevision = 0;
    if (kind == QStringLiteral("slot")) {
        entry = m_slots.value(id);
        slotId = id;
        slotRevision = entry.revision;
    } else if (kind == QStringLiteral("variant")) {
        entry = m_variants.value(id);
        if (!entry.parentSlotId.isEmpty()) {
            const auto slotIt = m_slots.constFind(entry.parentSlotId);
            if (slotIt != m_slots.constEnd() && slotIt->revision != entry.revision) {
                refreshSlotAndServeVariant(QPointer<QTcpSocket>(socket), entry.parentSlotId, id,
                                           entry.variantIndex, headOnly, kMaxRedirects);
                return;
            }
        }
    }

    if (!isAllowedUpstreamUrl(entry.url, entry.allowLoopback)) {
        sendResponse(socket, 404, "Not Found", "text/plain", "unknown stream\n", headOnly);
        return;
    }

    fetchUpstreamManifest(QPointer<QTcpSocket>(socket), entry.url, entry.allowLoopback, headOnly, kMaxRedirects,
                          slotId, slotRevision);
}

void HlsLiveEdgeProxy::warmStream(const QString &slotId, const QUrl &upstreamUrl) {
    if (!isValidSlotId(slotId) || !isAllowedUpstreamUrl(upstreamUrl, /*allowLoopback=*/false))
        return;
    if (!ensureStarted())
        return;
    const QString key = upstreamUrl.toString(QUrl::FullyEncoded);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (const auto it = m_warmCache.constFind(key); it != m_warmCache.constEnd() && (now - it->cachedAtMs) < 2500)
        return;
    if (m_warmInFlight.contains(key))
        return;
    m_warmInFlight.insert(key);
    warmManifestHop(upstreamUrl, key, /*allowLoopback=*/false, kMaxRedirects, /*warmFirstVariant=*/true,
                    m_generation);
}

void HlsLiveEdgeProxy::putWarmManifest(const QString &key, const QByteArray &manifest,
                                       const QUrl &effectiveUrl) {
    if (key.isEmpty() || manifest.isEmpty())
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!m_warmCache.contains(key)) {
        while (m_warmOrder.size() >= kMaxWarmCacheEntries) {
            const QString evict = m_warmOrder.dequeue();
            m_warmCache.remove(evict);
        }
        m_warmOrder.enqueue(key);
    }
    m_warmCache.insert(key, WarmEntry{manifest, effectiveUrl, now});
}

void HlsLiveEdgeProxy::warmManifestHop(const QUrl &targetUrl, const QString &inFlightKey, bool allowLoopback,
                                       int redirectsRemaining, bool warmFirstVariant, quint64 generation) {
    if (generation != m_generation || !isRunning())
        return;
    auto startGet = [this, targetUrl, inFlightKey, allowLoopback, redirectsRemaining, warmFirstVariant, generation]() {
        if (generation != m_generation || !isRunning())
            return;
        const QString key = targetUrl.toString(QUrl::FullyEncoded);
        QNetworkRequest req(targetUrl);
        req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kProxyUserAgent));
        req.setRawHeader("Accept", "application/vnd.apple.mpegurl, application/x-mpegURL, */*");
        req.setTransferTimeout(kWarmTimeoutMs);
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);

        QNetworkReply *reply = m_network.get(req);
        m_activeReplies.insert(reply);
        auto buf = std::make_shared<QByteArray>();
        auto oversized = std::make_shared<bool>(false);
        connect(reply, &QNetworkReply::downloadProgress, this, [reply, oversized](qint64 rec, qint64 total) {
            if (rec > kMaxManifestBytes || total > kMaxManifestBytes) {
                *oversized = true;
                reply->abort();
            }
        });
        connect(reply, &QNetworkReply::readyRead, this, [reply, buf, oversized]() {
            if (*oversized)
                return;
            const QByteArray chunk = reply->readAll();
            if (buf->size() + chunk.size() > kMaxManifestBytes) {
                *oversized = true;
                reply->abort();
                return;
            }
            buf->append(chunk);
        });
        connect(reply, &QNetworkReply::finished, this,
                [this, reply, targetUrl, key, inFlightKey, allowLoopback, redirectsRemaining, warmFirstVariant,
                 generation, buf, oversized] {
                    m_activeReplies.remove(reply);
                    reply->deleteLater();
                    if (generation != m_generation || !isRunning())
                        return;

                    const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                    if ((code == 301 || code == 302 || code == 303 || code == 307 || code == 308)
                        && redirectsRemaining > 0) {
                        const QUrl nextUrl =
                            targetUrl.resolved(reply->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl());
                        if (isAllowedUpstreamUrl(nextUrl, allowLoopback)) {
                            warmManifestHop(nextUrl, inFlightKey, allowLoopback, redirectsRemaining - 1,
                                            warmFirstVariant, generation);
                            return;
                        }
                        m_warmInFlight.remove(inFlightKey);
                        return;
                    }

                    m_warmInFlight.remove(inFlightKey);
                    if (*oversized || reply->error() != QNetworkReply::NoError || code < 200 || code >= 300)
                        return;
                    const QByteArray tail = reply->readAll();
                    if (buf->size() + tail.size() > kMaxManifestBytes)
                        return;
                    buf->append(tail);
                    if (buf->isEmpty())
                        return;

                    const QUrl effectiveUrl = reply->url().isValid() ? reply->url() : targetUrl;
                    QUrl firstVariantUpstream;
                    rewritePlaylist(
                        *buf, effectiveUrl,
                        [&firstVariantUpstream](const QUrl &variantUrl) -> QUrl {
                            if (firstVariantUpstream.isEmpty())
                                firstVariantUpstream = variantUrl;
                            return variantUrl;
                        },
                        kDefaultLiveEdgeSegments, allowLoopback);

                    putWarmManifest(inFlightKey, *buf, effectiveUrl);
                    if (key != inFlightKey)
                        putWarmManifest(key, *buf, effectiveUrl);
                    const QString effKey = effectiveUrl.toString(QUrl::FullyEncoded);
                    if (effKey != key && effKey != inFlightKey)
                        putWarmManifest(effKey, *buf, effectiveUrl);

                    if (warmFirstVariant && firstVariantUpstream.isValid()
                        && isAllowedUpstreamUrl(firstVariantUpstream, allowLoopback)) {
                        const QString varKey = firstVariantUpstream.toString(QUrl::FullyEncoded);
                        if (!m_warmInFlight.contains(varKey)) {
                            m_warmInFlight.insert(varKey);
                            warmManifestHop(firstVariantUpstream, varKey, allowLoopback, kMaxRedirects, false,
                                            generation);
                        }
                    }
                });
    };

    if (allowLoopback && isLoopbackLiteralHost(targetUrl.host())) {
        startGet();
        return;
    }
    QPointer<HlsLiveEdgeProxy> guard(this);
    QHostInfo::lookupHost(targetUrl.host(), this, [guard, inFlightKey, startGet, generation](const QHostInfo &info) {
        if (!guard || generation != guard->m_generation || !guard->isRunning())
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
            guard->m_warmInFlight.remove(inFlightKey);
            return;
        }
        startGet();
    });
}

void HlsLiveEdgeProxy::refreshSlotAndServeVariant(QPointer<QTcpSocket> sockGuard, const QString &slotId,
                                                  const QString &requestedVarId, int requestedVariantIndex,
                                                  bool headOnly, int redirectsRemaining,
                                                  const QUrl &overrideUrl, bool hasOverrideLoopback,
                                                  bool overrideLoopback, quint64 expectedSlotRevision) {
    if (!sockGuard || sockGuard->state() != QAbstractSocket::ConnectedState)
        return;

    QUrl slotUrl;
    bool slotLoopback = false;
    quint64 targetSlotRev = expectedSlotRevision;
    if (overrideUrl.isValid() && targetSlotRev > 0) {
        slotUrl = overrideUrl;
        slotLoopback = hasOverrideLoopback ? overrideLoopback : false;
    } else {
        const auto slotIt = m_slots.constFind(slotId);
        if (slotIt == m_slots.constEnd() || !isAllowedUpstreamUrl(slotIt->url, slotIt->allowLoopback)) {
            sendResponse(sockGuard, 404, "Not Found", "text/plain", "unknown stream\n", headOnly);
            return;
        }
        slotUrl = slotIt->url;
        slotLoopback = slotIt->allowLoopback;
        targetSlotRev = slotIt->revision;
    }

    if (!isAllowedUpstreamUrl(slotUrl, slotLoopback)) {
        sendResponse(sockGuard, 404, "Not Found", "text/plain", "unknown stream\n", headOnly);
        return;
    }

    auto startGet = [this, sockGuard, slotId, requestedVarId, requestedVariantIndex, headOnly,
                     redirectsRemaining, slotUrl, slotLoopback, targetSlotRev]() {
        if (!sockGuard || sockGuard->state() != QAbstractSocket::ConnectedState)
            return;
        QNetworkRequest req(slotUrl);
        req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kProxyUserAgent));
        req.setRawHeader("Accept", "application/vnd.apple.mpegurl, application/x-mpegURL, */*");
        req.setTransferTimeout(kUpstreamTimeoutMs);
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);

        QNetworkReply *reply = m_network.get(req);
        m_activeReplies.insert(reply);
        auto buf = std::make_shared<QByteArray>();
        auto oversized = std::make_shared<bool>(false);
        connect(reply, &QNetworkReply::downloadProgress, this, [reply, oversized](qint64 rec, qint64 total) {
            if (rec > kMaxManifestBytes || total > kMaxManifestBytes) {
                *oversized = true;
                reply->abort();
            }
        });
        connect(reply, &QNetworkReply::readyRead, this, [reply, buf, oversized]() {
            if (*oversized)
                return;
            const QByteArray chunk = reply->readAll();
            if (buf->size() + chunk.size() > kMaxManifestBytes) {
                *oversized = true;
                reply->abort();
                return;
            }
            buf->append(chunk);
        });
        connect(reply, &QNetworkReply::finished, this,
                [this, reply, sockGuard, slotId, requestedVarId, requestedVariantIndex, headOnly,
                 redirectsRemaining, slotUrl, slotLoopback, targetSlotRev, buf, oversized] {
                    m_activeReplies.remove(reply);
                    reply->deleteLater();
                    if (!sockGuard || sockGuard->state() != QAbstractSocket::ConnectedState)
                        return;

                    const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                    if ((code == 301 || code == 302 || code == 303 || code == 307 || code == 308)
                        && redirectsRemaining > 0) {
                        const QUrl redirTarget = reply->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl();
                        const QUrl nextUrl = slotUrl.resolved(redirTarget);
                        if (isAllowedUpstreamUrl(nextUrl, slotLoopback)) {
                            refreshSlotAndServeVariant(sockGuard, slotId, requestedVarId, requestedVariantIndex,
                                                       headOnly, redirectsRemaining - 1, nextUrl, true,
                                                       slotLoopback, targetSlotRev);
                            return;
                        }
                        sendResponse(sockGuard, 502, "Bad Gateway", "text/plain", "blocked redirect target\n",
                                     headOnly);
                        return;
                    }

                    if (*oversized) {
                        sendResponse(sockGuard, 502, "Bad Gateway", "text/plain", "upstream manifest too large\n",
                                     headOnly);
                        return;
                    }
                    if (reply->error() != QNetworkReply::NoError || code < 200 || code >= 300) {
                        const int outCode = (code >= 400 && code < 600) ? code : 502;
                        sendResponse(sockGuard, outCode, "Upstream Error", "text/plain", "upstream error\n", headOnly);
                        return;
                    }
                    const QByteArray tail = reply->readAll();
                    if (buf->size() + tail.size() > kMaxManifestBytes) {
                        sendResponse(sockGuard, 502, "Bad Gateway", "text/plain", "upstream manifest too large\n",
                                     headOnly);
                        return;
                    }
                    buf->append(tail);

                    const auto slotItNow = m_slots.constFind(slotId);
                    if (slotItNow == m_slots.constEnd()) {
                        sendResponse(sockGuard, 404, "Not Found", "text/plain", "unknown stream\n", headOnly);
                        return;
                    }
                    if (slotItNow->revision != targetSlotRev) {
                        refreshSlotAndServeVariant(sockGuard, slotId, requestedVarId, requestedVariantIndex,
                                                   headOnly, kMaxRedirects);
                        return;
                    }

                    const QUrl effectiveUrl = reply->url().isValid() ? reply->url() : slotUrl;
                    QList<QUrl> newVariants;
                    const QByteArray rewritten = rewritePlaylist(
                        *buf, effectiveUrl,
                        [&newVariants](const QUrl &variantUrl) -> QUrl {
                            newVariants.append(variantUrl);
                            return variantUrl;
                        },
                        kDefaultLiveEdgeSegments, slotLoopback);

                    if (newVariants.isEmpty()) {
                        if (auto it = m_variants.find(requestedVarId); it != m_variants.end()) {
                            it->url = effectiveUrl;
                            it->allowLoopback = slotLoopback;
                            it->revision = targetSlotRev;
                        }
                        sendResponse(sockGuard, 200, "OK", "application/vnd.apple.mpegurl", rewritten, headOnly);
                        return;
                    }

                    const QList<QString> slotVarIds = m_slotVariants.value(slotId);
                    for (int i = 0; i < slotVarIds.size(); ++i) {
                        const QString &varId = slotVarIds.at(i);
                        if (varId.isEmpty())
                            continue;
                        if (auto it = m_variants.find(varId); it != m_variants.end()) {
                            const QUrl &refreshed = newVariants.at(qMin(i, newVariants.size() - 1));
                            it->url = refreshed;
                            it->allowLoopback = slotLoopback;
                            it->revision = targetSlotRev;
                        }
                    }

                    const QUrl targetVariantUrl =
                        newVariants.at(qBound(0, requestedVariantIndex, newVariants.size() - 1));
                    if (auto it = m_variants.find(requestedVarId); it != m_variants.end()) {
                        it->url = targetVariantUrl;
                        it->allowLoopback = slotLoopback;
                        it->revision = targetSlotRev;
                    }
                    fetchUpstreamManifest(sockGuard, targetVariantUrl, slotLoopback, headOnly, kMaxRedirects);
                });
    };

    if (slotLoopback && isLoopbackLiteralHost(slotUrl.host())) {
        startGet();
        return;
    }
    QPointer<HlsLiveEdgeProxy> guard(this);
    QHostInfo::lookupHost(slotUrl.host(), this, [guard, sockGuard, headOnly, startGet](const QHostInfo &info) {
        if (!guard || !sockGuard || sockGuard->state() != QAbstractSocket::ConnectedState)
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
            guard->sendResponse(sockGuard, 502, "Bad Gateway", "text/plain", "blocked upstream dns target\n", headOnly);
            return;
        }
        startGet();
    });
}

void HlsLiveEdgeProxy::fetchUpstreamManifest(QPointer<QTcpSocket> sockGuard, const QUrl &targetUrl,
                                             bool allowLoopback, bool headOnly, int redirectsRemaining,
                                             const QString &slotId, quint64 slotRevision) {
    if (!sockGuard || sockGuard->state() != QAbstractSocket::ConnectedState)
        return;

    auto rewriteAndSend = [this, allowLoopback, slotId, slotRevision, headOnly](
                              QPointer<QTcpSocket> targetSock, const QByteArray &rawBytes, const QUrl &effectiveUrl) {
        int nextVariantIdx = 0;
        const QByteArray rewritten = rewritePlaylist(
            rawBytes, effectiveUrl,
            [this, allowLoopback, &slotId, slotRevision, &nextVariantIdx](const QUrl &variantUrl) -> QUrl {
                const QString varId =
                    registerVariantUrl(variantUrl, allowLoopback, slotId, nextVariantIdx++, slotRevision);
                return QUrl(QStringLiteral("http://127.0.0.1:%1/hls/%2/variant/%3.m3u8")
                                .arg(m_server.serverPort())
                                .arg(QString::fromLatin1(m_token), varId));
            },
            kDefaultLiveEdgeSegments, allowLoopback);
        sendResponse(targetSock, 200, "OK", "application/vnd.apple.mpegurl", rewritten, headOnly);
    };

    const QString cacheKey = targetUrl.toString(QUrl::FullyEncoded);
    if (const auto warmIt = m_warmCache.constFind(cacheKey); warmIt != m_warmCache.constEnd()) {
        const qint64 ageMs = QDateTime::currentMSecsSinceEpoch() - warmIt->cachedAtMs;
        if (ageMs >= 0 && ageMs < kWarmManifestTtlMs) {
            const QByteArray cached = warmIt->manifest;
            const QUrl effectiveUrl = warmIt->effectiveUrl.isValid() ? warmIt->effectiveUrl : targetUrl;
            m_warmCache.remove(cacheKey);
            m_warmOrder.removeAll(cacheKey);
            rewriteAndSend(sockGuard, cached, effectiveUrl);
            return;
        }
        m_warmCache.remove(cacheKey);
        m_warmOrder.removeAll(cacheKey);
    }

    auto startGet = [this, sockGuard, targetUrl, allowLoopback, headOnly, redirectsRemaining, slotId, slotRevision,
                     rewriteAndSend]() {
        if (!sockGuard || sockGuard->state() != QAbstractSocket::ConnectedState)
            return;
        QNetworkRequest req(targetUrl);
        req.setHeader(QNetworkRequest::UserAgentHeader, QString::fromLatin1(kProxyUserAgent));
        req.setRawHeader("Accept", "application/vnd.apple.mpegurl, application/x-mpegURL, */*");
        req.setTransferTimeout(kUpstreamTimeoutMs);
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);

        QNetworkReply *reply = m_network.get(req);
        m_activeReplies.insert(reply);
        auto buf = std::make_shared<QByteArray>();
        auto oversized = std::make_shared<bool>(false);
        connect(reply, &QNetworkReply::downloadProgress, this, [reply, oversized](qint64 rec, qint64 total) {
            if (rec > kMaxManifestBytes || total > kMaxManifestBytes) {
                *oversized = true;
                reply->abort();
            }
        });
        connect(reply, &QNetworkReply::readyRead, this, [reply, buf, oversized]() {
            if (*oversized)
                return;
            const QByteArray chunk = reply->readAll();
            if (buf->size() + chunk.size() > kMaxManifestBytes) {
                *oversized = true;
                reply->abort();
                return;
            }
            buf->append(chunk);
        });
        connect(reply, &QNetworkReply::finished, this,
                [this, reply, sockGuard, targetUrl, allowLoopback, headOnly, redirectsRemaining, slotId, slotRevision,
                 rewriteAndSend, buf, oversized] {
                    m_activeReplies.remove(reply);
                    reply->deleteLater();
                    if (!sockGuard || sockGuard->state() != QAbstractSocket::ConnectedState)
                        return;

                    const int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                    if ((code == 301 || code == 302 || code == 303 || code == 307 || code == 308)
                        && redirectsRemaining > 0) {
                        const QUrl redirTarget = reply->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl();
                        const QUrl nextUrl = targetUrl.resolved(redirTarget);
                        if (isAllowedUpstreamUrl(nextUrl, allowLoopback)) {
                            fetchUpstreamManifest(sockGuard, nextUrl, allowLoopback, headOnly, redirectsRemaining - 1,
                                                  slotId, slotRevision);
                            return;
                        }
                        sendResponse(sockGuard, 502, "Bad Gateway", "text/plain", "blocked redirect target\n",
                                     headOnly);
                        return;
                    }

                    if (*oversized) {
                        sendResponse(sockGuard, 502, "Bad Gateway", "text/plain", "upstream manifest too large\n",
                                     headOnly);
                        return;
                    }
                    if (reply->error() != QNetworkReply::NoError || code < 200 || code >= 300) {
                        const int outCode = (code >= 400 && code < 600) ? code : 502;
                        sendResponse(sockGuard, outCode, "Upstream Error", "text/plain", "upstream error\n", headOnly);
                        return;
                    }
                    const QByteArray tail = reply->readAll();
                    if (buf->size() + tail.size() > kMaxManifestBytes) {
                        sendResponse(sockGuard, 502, "Bad Gateway", "text/plain", "upstream manifest too large\n",
                                     headOnly);
                        return;
                    }
                    buf->append(tail);

                    const QUrl effectiveUrl = reply->url().isValid() ? reply->url() : targetUrl;
                    rewriteAndSend(sockGuard, *buf, effectiveUrl);
                });
    };

    if (allowLoopback && isLoopbackLiteralHost(targetUrl.host())) {
        startGet();
        return;
    }
    QPointer<HlsLiveEdgeProxy> guard(this);
    QHostInfo::lookupHost(targetUrl.host(), this, [guard, sockGuard, headOnly, startGet](const QHostInfo &info) {
        if (!guard || !sockGuard || sockGuard->state() != QAbstractSocket::ConnectedState)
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
            guard->sendResponse(sockGuard, 502, "Bad Gateway", "text/plain", "blocked upstream dns target\n", headOnly);
            return;
        }
        startGet();
    });
}

void HlsLiveEdgeProxy::sendResponse(QTcpSocket *socket, int statusCode, const QByteArray &reason,
                                    const QByteArray &contentType, const QByteArray &body, bool headOnly) {
    if (!socket || socket->state() != QAbstractSocket::ConnectedState)
        return;
    QByteArray resp;
    resp.reserve(320 + (headOnly ? 0 : body.size()));
    resp.append("HTTP/1.1 ");
    resp.append(QByteArray::number(statusCode));
    resp.append(' ');
    resp.append(reason);
    resp.append("\r\nContent-Type: ");
    resp.append(contentType);
    resp.append("\r\nX-Content-Type-Options: nosniff"
                "\r\nReferrer-Policy: no-referrer"
                "\r\nCache-Control: no-store, no-cache"
                "\r\nConnection: close"
                "\r\nContent-Length: ");
    resp.append(QByteArray::number(body.size()));
    resp.append("\r\n\r\n");
    if (!headOnly)
        resp.append(body);
    socket->write(resp);
    socket->disconnectFromHost();
}

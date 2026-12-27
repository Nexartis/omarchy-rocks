#include "ocme_directory_client.h"

#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QHostInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <algorithm>
#include <climits>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "platform/app_identity.h"
#include "platform/fs_util.h"

namespace {

constexpr int kMaxOriginLength = 512;
constexpr int kMaxUrlLength = 2048;
constexpr int kMaxSocialLinks = 12;
constexpr int kMaxOriginAliases = 10;
constexpr int kMaxFeaturedChannels = 3;

bool hasControlChars(const QString &s) {
    for (const QChar c : s) {
        const ushort u = c.unicode();
        if (u <= 0x1F || u == 0x7F)
            return true;
    }
    return false;
}

bool hasWhitespace(const QString &s) {
    for (const QChar c : s) {
        if (c.isSpace())
            return true;
    }
    return false;
}

bool isInactiveStatus(const QString &status) {
    return status == QStringLiteral("inactive") || status == QStringLiteral("draft")
           || status == QStringLiteral("archived");
}

bool isValidVisibility(const QString &v) {
    return v == QStringLiteral("public") || v == QStringLiteral("coming_soon")
           || v == QStringLiteral("unlisted") || v == QStringLiteral("hidden");
}

int parseBoundedInt(const QJsonValue &val, int minVal, int maxVal, int fallback) {
    if (!val.isDouble())
        return fallback;
    const double d = val.toDouble();
    if (!std::isfinite(d) || d != std::floor(d))
        return fallback;
    if (d < static_cast<double>(minVal) || d > static_cast<double>(maxVal))
        return fallback;
    return static_cast<int>(d);
}

QString deriveHostFromOrigin(const QString &origin) {
    const QUrl u(origin);
    QString host = u.host().toLower();
    if (host.startsWith(QStringLiteral("www.")))
        host = host.mid(4);
    return host;
}

bool compareChannels(const OcmeChannel &a, const OcmeChannel &b) {
    if (a.sortOrder != b.sortOrder)
        return a.sortOrder < b.sortOrder;
    const int numA = a.channelNumber > 0 ? a.channelNumber : INT_MAX;
    const int numB = b.channelNumber > 0 ? b.channelNumber : INT_MAX;
    if (numA != numB)
        return numA < numB;
    return QString::compare(a.name, b.name, Qt::CaseInsensitive) < 0;
}

bool channelsEqual(const QList<OcmeChannel> &a, const QList<OcmeChannel> &b) {
    if (a.size() != b.size())
        return false;
    for (int i = 0; i < a.size(); ++i) {
        const auto &x = a.at(i);
        const auto &y = b.at(i);
        if (x.id != y.id || x.name != y.name || x.tagline != y.tagline || x.channelNumber != y.channelNumber
            || x.directoryVisibility != y.directoryVisibility || x.status != y.status
            || x.hlsMasterUrl != y.hlsMasterUrl || x.nowPlayingUrl != y.nowPlayingUrl
            || x.updatedAt != y.updatedAt || x.branding.accentColor != y.branding.accentColor
            || x.branding.posterUrl != y.branding.posterUrl || x.branding.logoUrl != y.branding.logoUrl) {
            return false;
        }
    }
    return true;
}

} // namespace

bool OcmeChannel::isPlayable() const {
    if (directoryVisibility == QStringLiteral("coming_soon") || directoryVisibility == QStringLiteral("hidden"))
        return false;
    if (isInactiveStatus(status))
        return false;
    return !hlsMasterUrl.isEmpty() || !hlsUrl.isEmpty() || !publicOrigin.isEmpty();
}

QString OcmeChannel::canonicalLocalChannelId() const {
    const QString lowerOrigin = publicOrigin.toLower();
    if (channelNumber == 1 || id == QStringLiteral("mvc-live") || slug == QStringLiteral("aimvc")
        || lowerOrigin == QStringLiteral("https://www.musicvideochannel.ai")
        || lowerOrigin == QStringLiteral("https://musicvideochannel.ai")) {
        return QStringLiteral("mvc-live");
    }
    if (!slug.isEmpty())
        return QStringLiteral("ocme-") + slug;
    QString safeId = id.toLower();
    static const QRegularExpression nonAlnum(QStringLiteral("[^a-z0-9_-]+"));
    safeId.replace(nonAlnum, QStringLiteral("-"));
    return QStringLiteral("ocme-") + safeId;
}

QString OcmeChannel::displayDomain() const {
    if (!publicOrigin.isEmpty())
        return deriveHostFromOrigin(publicOrigin);
    if (!url.isEmpty())
        return deriveHostFromOrigin(url);
    return {};
}

OcmeDirectoryClient::OcmeDirectoryClient(QNetworkAccessManager *nam, const QString &cacheFilePath, QObject *parent)
    : QObject(parent), m_nam(nam), m_cacheFilePath(cacheFilePath) {
    const QString envOverride = AppIdentity{}.readEnv(QStringLiteral("OCME_REGISTRY_ORIGIN"));
    if (!envOverride.isEmpty())
        setRegistryOriginOverride(envOverride);
}

OcmeDirectoryClient::~OcmeDirectoryClient() {
    if (m_activeReply) {
        m_activeReply->disconnect(this);
        m_activeReply->abort();
        m_activeReply->deleteLater();
    }
}

void OcmeDirectoryClient::setCacheFilePath(const QString &path) {
    m_cacheFilePath = path;
}

void OcmeDirectoryClient::setRegistryOriginOverride(const QString &origin) {
    const QString normalized = normalizeHttpsOrigin(origin);
    m_registryOriginOverride = normalized;
}

QString OcmeDirectoryClient::resolvedEndpointUrl(bool includeComingSoon) const {
    const QString base = m_registryOriginOverride.isEmpty() ? QString::fromLatin1(kDefaultRegistryOrigin)
                                                            : m_registryOriginOverride;
    return base + QString::fromLatin1(kPublicChannelsPath)
           + (includeComingSoon ? QStringLiteral("?includeComingSoon=1") : QString());
}

QString OcmeDirectoryClient::sanitizeText(const QString &raw, int maxLen) {
    if (raw.isEmpty() || maxLen <= 0)
        return {};
    QString cleaned;
    cleaned.reserve(qMin(raw.size(), maxLen + 16));
    for (const QChar c : raw) {
        const ushort u = c.unicode();
        if (u <= 0x1F || u == 0x7F)
            cleaned.append(QLatin1Char(' '));
        else
            cleaned.append(c);
    }
    cleaned = cleaned.trimmed();
    if (cleaned.isEmpty())
        return {};
    return cleaned.left(maxLen);
}

QString OcmeDirectoryClient::normalizeHexColor(const QString &raw) {
    const QString t = raw.trimmed();
    static const QRegularExpression re(QStringLiteral("^#(?:[0-9a-fA-F]{3}|[0-9a-fA-F]{6}|[0-9a-fA-F]{8})$"));
    if (!re.match(t).hasMatch())
        return {};
    return t.toLower();
}

QString OcmeDirectoryClient::normalizeSlug(const QString &raw) {
    const QString s = sanitizeText(raw, 80).toLower();
    static const QRegularExpression re(QStringLiteral("^[a-z0-9]+(?:-[a-z0-9]+)*$"));
    if (!re.match(s).hasMatch())
        return {};
    return s;
}

QString OcmeDirectoryClient::sanitizeEtag(const QString &raw) {
    QString s = raw.trimmed();
    if (s.isEmpty() || s.size() > 256 || hasControlChars(s))
        return {};
    return s;
}

QString OcmeDirectoryClient::formatChannelNumber(int channelNumber) {
    if (channelNumber < 1 || channelNumber > 999999)
        return {};
    if (channelNumber < 100)
        return QStringLiteral("CH %1").arg(channelNumber, 2, 10, QLatin1Char('0'));
    return QStringLiteral("CH %1").arg(channelNumber);
}

bool OcmeDirectoryClient::isGlobalIpAddress(const QHostAddress &addr) {
    if (addr.isNull() || addr.isLoopback() || addr.isLinkLocal() || addr.isMulticast() || addr.isBroadcast())
        return false;
    bool ok4 = false;
    const quint32 ip4 = addr.toIPv4Address(&ok4);
    if (ok4) {
        const quint8 a = (ip4 >> 24) & 0xFF;
        const quint8 b = (ip4 >> 16) & 0xFF;
        const quint8 c = (ip4 >> 8) & 0xFF;
        if (a == 0 || a == 10 || a == 127)
            return false;
        if (a == 100 && (b >= 64 && b <= 127)) // CGNAT 100.64.0.0/10
            return false;
        if (a == 169 && b == 254) // Link-local
            return false;
        if (a == 172 && (b >= 16 && b <= 31)) // RFC1918
            return false;
        if (a == 192 && b == 0 && (c == 0 || c == 2)) // IETF protocol / TEST-NET-1
            return false;
        if (a == 192 && b == 168) // RFC1918
            return false;
        if (a == 198 && (b == 18 || b == 19)) // Benchmarking
            return false;
        if (a == 198 && b == 51 && c == 100) // TEST-NET-2
            return false;
        if (a == 203 && b == 0 && c == 113) // TEST-NET-3
            return false;
        if (a >= 224) // Multicast / reserved
            return false;
        return true;
    }
    if (addr.protocol() == QAbstractSocket::IPv6Protocol) {
        if (addr.isUniqueLocalUnicast() || addr.isSiteLocal())
            return false;
        // Reject IPv6 tunneling/transition/documentation prefixes (NAT64, 6to4, Teredo, 2001:db8::/32).
        const Q_IPV6ADDR v6 = addr.toIPv6Address();
        if (v6[0] == 0x00 && v6[1] == 0x64 && v6[2] == 0xff && v6[3] == 0x9b) // 64:ff9b::/96 NAT64
            return false;
        if (v6[0] == 0x20 && v6[1] == 0x02) // 2002::/16 6to4
            return false;
        if (v6[0] == 0x20 && v6[1] == 0x01 && v6[2] == 0x00 && v6[3] == 0x00) // 2001::/32 Teredo
            return false;
        if (v6[0] == 0x20 && v6[1] == 0x01 && v6[2] == 0x0d && v6[3] == 0xb8) // 2001:db8::/32 Docs
            return false;
        return addr.isGlobal();
    }
    return false;
}

bool OcmeDirectoryClient::isPublicHostname(const QString &hostname) {
    QString raw = hostname.trimmed().toLower();
    while (raw.endsWith(QLatin1Char('.')))
        raw.chop(1);
    if (raw.isEmpty() || raw.contains(QLatin1Char(':')) || raw.startsWith(QLatin1Char('['))
        || raw.contains(QLatin1Char('*')) || hasControlChars(raw) || hasWhitespace(raw)) {
        return false;
    }

    // Canonicalize to ASCII ACE FIRST so non-ASCII IDNA dot equivalents cannot bypass suffix/IP checks.
    const QByteArray ace = QUrl::toAce(raw);
    if (ace.isEmpty())
        return false;
    QString host = QString::fromLatin1(ace).toLower();
    while (host.endsWith(QLatin1Char('.')))
        host.chop(1);
    if (host.isEmpty() || !host.contains(QLatin1Char('.')) || host.contains(QLatin1Char(':'))
        || host.contains(QLatin1Char('*')) || hasControlChars(host) || hasWhitespace(host)) {
        return false;
    }

    QHostAddress addr;
    if (addr.setAddress(host) || addr.setAddress(raw))
        return false;

    static const QRegularExpression ipv4Re(QStringLiteral("^\\d{1,3}(?:\\.\\d{1,3}){3}$"));
    static const QRegularExpression numericHexRe(QStringLiteral("^(?:\\d+|0x[0-9a-f]+)$"));
    static const QRegularExpression shorthandIpv4Re(
        QStringLiteral("^(?:0x[0-9a-f]+|0[0-7]*|[0-9]+)(?:\\.(?:0x[0-9a-f]+|0[0-7]*|[0-9]+)){0,3}$"));
    if (ipv4Re.match(host).hasMatch() || numericHexRe.match(host).hasMatch()
        || shorthandIpv4Re.match(host).hasMatch()) {
        return false;
    }

    if (host == QStringLiteral("localhost") || host == QStringLiteral("metadata.goog")
        || host == QStringLiteral("instance-data") || host.endsWith(QStringLiteral(".localhost"))
        || host.endsWith(QStringLiteral(".local")) || host.endsWith(QStringLiteral(".internal"))
        || host.endsWith(QStringLiteral(".localdomain")) || host.endsWith(QStringLiteral(".arpa"))
        || host.endsWith(QStringLiteral(".metadata.goog")) || host.endsWith(QStringLiteral(".instance-data"))
        || host.endsWith(QStringLiteral(".nip.io")) || host.endsWith(QStringLiteral(".sslip.io"))
        || host.endsWith(QStringLiteral(".localtest.me"))) {
        return false;
    }

    const QStringList labels = host.split(QLatin1Char('.'));
    if (labels.size() < 2)
        return false;
    for (const QString &label : labels) {
        if (label.isEmpty() || label.startsWith(QStringLiteral("xn--")) || label.startsWith(QLatin1Char('-'))
            || label.endsWith(QLatin1Char('-'))) {
            return false;
        }
    }
    return true;
}

QString OcmeDirectoryClient::normalizeHttpsOrigin(const QString &raw) {
    const QString trimmed = raw.trimmed();
    if (trimmed.isEmpty() || trimmed.size() > kMaxOriginLength || hasControlChars(trimmed) || hasWhitespace(trimmed)
        || trimmed.contains(QLatin1Char('*'))) {
        return {};
    }
    const QUrl parsed(trimmed, QUrl::StrictMode);
    if (!parsed.isValid() || parsed.isRelative())
        return {};
    if (parsed.scheme().compare(QStringLiteral("https"), Qt::CaseInsensitive) != 0)
        return {};
    if (!parsed.userInfo().isEmpty() || !parsed.userName().isEmpty() || !parsed.password().isEmpty()
        || parsed.authority().contains(QLatin1Char('@'))) {
        return {};
    }
    const int port = parsed.port(-1);
    if (port != -1 && port != 443)
        return {};
    QString host = parsed.host().toLower();
    while (host.endsWith(QLatin1Char('.')))
        host.chop(1);
    if (!isPublicHostname(host))
        return {};
    const QByteArray ace = QUrl::toAce(host);
    if (ace.isEmpty())
        return {};
    QString canonicalHost = QString::fromLatin1(ace).toLower();
    while (canonicalHost.endsWith(QLatin1Char('.')))
        canonicalHost.chop(1);
    return QStringLiteral("https://") + canonicalHost;
}

QString OcmeDirectoryClient::normalizeHttpsUrl(const QString &raw) {
    const QString trimmed = raw.trimmed();
    if (trimmed.isEmpty() || trimmed.size() > kMaxUrlLength || hasControlChars(trimmed) || hasWhitespace(trimmed)
        || trimmed.contains(QLatin1Char('*'))) {
        return {};
    }
    const QUrl parsed(trimmed, QUrl::StrictMode);
    if (!parsed.isValid() || parsed.isRelative())
        return {};
    if (parsed.scheme().compare(QStringLiteral("https"), Qt::CaseInsensitive) != 0)
        return {};
    if (!parsed.userInfo().isEmpty() || !parsed.userName().isEmpty() || !parsed.password().isEmpty()
        || parsed.authority().contains(QLatin1Char('@'))) {
        return {};
    }
    const int port = parsed.port(-1);
    if (port != -1 && port != 443)
        return {};
    QString host = parsed.host().toLower();
    while (host.endsWith(QLatin1Char('.')))
        host.chop(1);
    if (!isPublicHostname(host))
        return {};
    const QByteArray ace = QUrl::toAce(host);
    if (ace.isEmpty())
        return {};
    QString canonicalHost = QString::fromLatin1(ace).toLower();
    while (canonicalHost.endsWith(QLatin1Char('.')))
        canonicalHost.chop(1);
    QUrl clean = parsed;
    clean.setScheme(QStringLiteral("https"));
    clean.setHost(canonicalHost);
    if (clean.port(-1) == 443)
        clean.setPort(-1);
    return clean.toString(QUrl::FullyEncoded);
}

QString OcmeDirectoryClient::resolvePublicHttpsUrl(const QString &rawOrRelPath, const QString &publicOrigin) {
    const QString trimmed = rawOrRelPath.trimmed();
    if (trimmed.isEmpty() || trimmed.size() > kMaxUrlLength || hasControlChars(trimmed) || hasWhitespace(trimmed))
        return {};
    if (trimmed.startsWith(QLatin1Char('/'))) {
        if (trimmed.startsWith(QStringLiteral("//")))
            return {};
        const QString safeOrigin = normalizeHttpsOrigin(publicOrigin);
        if (safeOrigin.isEmpty())
            return {};
        const QUrl resolved = QUrl(safeOrigin).resolved(QUrl(trimmed));
        return normalizeHttpsUrl(resolved.toString(QUrl::FullyEncoded));
    }
    return normalizeHttpsUrl(trimmed);
}

bool OcmeDirectoryClient::parseChannel(const QJsonObject &raw, OcmeChannel *out) {
    if (!out)
        return false;
    OcmeChannel ch;
    ch.id = sanitizeText(raw.value(QStringLiteral("id")).toString(), 128);
    ch.name = sanitizeText(raw.value(QStringLiteral("name")).toString(), 160);
    if (ch.id.isEmpty() || ch.name.isEmpty())
        return false;

    ch.publicOrigin = normalizeHttpsOrigin(raw.value(QStringLiteral("publicOrigin")).toString());
    ch.url = normalizeHttpsOrigin(raw.value(QStringLiteral("url")).toString());
    if (ch.url.isEmpty())
        ch.url = ch.publicOrigin;
    if (ch.publicOrigin.isEmpty())
        ch.publicOrigin = ch.url;
    if (ch.publicOrigin.isEmpty())
        return false;

    const QJsonObject brandObj = raw.value(QStringLiteral("branding")).toObject();
    ch.branding.displayName = sanitizeText(brandObj.value(QStringLiteral("displayName")).toString(), 160);
    ch.branding.shortName = sanitizeText(brandObj.value(QStringLiteral("shortName")).toString(), 40);
    ch.branding.tagline = sanitizeText(brandObj.value(QStringLiteral("tagline")).toString(), 200);
    if (brandObj.contains(QStringLiteral("isFeatured")) && brandObj.value(QStringLiteral("isFeatured")).isBool()) {
        ch.branding.hasIsFeatured = true;
        ch.branding.isFeatured = brandObj.value(QStringLiteral("isFeatured")).toBool();
    }
    ch.branding.featuredRank = parseBoundedInt(brandObj.value(QStringLiteral("featuredRank")), 1, kMaxFeaturedChannels, 0);
    ch.branding.featuredBadge = sanitizeText(brandObj.value(QStringLiteral("featuredBadge")).toString(), 40);
    ch.branding.logoUrl = resolvePublicHttpsUrl(brandObj.value(QStringLiteral("logoUrl")).toString(), ch.publicOrigin);
    ch.branding.posterUrl = resolvePublicHttpsUrl(brandObj.value(QStringLiteral("posterUrl")).toString(), ch.publicOrigin);
    ch.branding.accentColor = normalizeHexColor(brandObj.value(QStringLiteral("accentColor")).toString());
    if (ch.branding.accentColor.isEmpty())
        ch.branding.accentColor = normalizeHexColor(raw.value(QStringLiteral("accentColor")).toString());
    ch.branding.placeholder = brandObj.value(QStringLiteral("placeholder")).toBool(false);

    if (brandObj.value(QStringLiteral("socialLinks")).isObject()) {
        const QJsonObject socials = brandObj.value(QStringLiteral("socialLinks")).toObject();
        static const QRegularExpression keyRe(QStringLiteral("^[a-z0-9_-]{1,32}$"));
        for (auto it = socials.constBegin(); it != socials.constEnd(); ++it) {
            if (ch.branding.socialLinks.size() >= kMaxSocialLinks)
                break;
            const QString k = it.key().trimmed().toLower();
            if (!keyRe.match(k).hasMatch())
                continue;
            const QString safeUrl = normalizeHttpsUrl(it.value().toString());
            if (!safeUrl.isEmpty())
                ch.branding.socialLinks.insert(k, safeUrl);
        }
    }

    if (brandObj.value(QStringLiteral("originAliases")).isArray()) {
        const QJsonArray aliases = brandObj.value(QStringLiteral("originAliases")).toArray();
        for (const QJsonValue &v : aliases) {
            if (ch.branding.originAliases.size() >= kMaxOriginAliases)
                break;
            const QString a = normalizeHttpsOrigin(v.toString());
            if (!a.isEmpty() && !ch.branding.originAliases.contains(a))
                ch.branding.originAliases.append(a);
        }
    }

    if (brandObj.value(QStringLiteral("streamOverrides")).isObject()) {
        const QJsonObject ov = brandObj.value(QStringLiteral("streamOverrides")).toObject();
        ch.branding.streamOverrides.hlsMasterUrl =
            resolvePublicHttpsUrl(ov.value(QStringLiteral("hlsMasterUrl")).toString(), ch.publicOrigin);
        ch.branding.streamOverrides.hlsUrl =
            resolvePublicHttpsUrl(ov.value(QStringLiteral("hlsUrl")).toString(), ch.publicOrigin);
        ch.branding.streamOverrides.nowPlayingUrl =
            resolvePublicHttpsUrl(ov.value(QStringLiteral("nowPlayingUrl")).toString(), ch.publicOrigin);
        ch.branding.streamOverrides.tvGuideUrl =
            resolvePublicHttpsUrl(ov.value(QStringLiteral("tvGuideUrl")).toString(), ch.publicOrigin);
    }

    if (!ch.branding.displayName.isEmpty())
        ch.name = ch.branding.displayName;
    ch.shortName = sanitizeText(raw.value(QStringLiteral("shortName")).toString(), 40);
    if (ch.shortName.isEmpty())
        ch.shortName = ch.branding.shortName;
    ch.slug = normalizeSlug(raw.value(QStringLiteral("slug")).toString());
    ch.tagline = sanitizeText(raw.value(QStringLiteral("tagline")).toString(), 200);
    if (ch.tagline.isEmpty())
        ch.tagline = ch.branding.tagline;
    if (ch.tagline.isEmpty())
        ch.tagline = QStringLiteral("24/7 Open Creator Broadcast");
    ch.description = sanitizeText(raw.value(QStringLiteral("description")).toString(), 2000);

    ch.channelNumber = parseBoundedInt(raw.value(QStringLiteral("channelNumber")), 1, 999999, 0);
    ch.displayNumber = sanitizeText(raw.value(QStringLiteral("displayNumber")).toString(), 24);
    if (ch.displayNumber.isEmpty() && ch.channelNumber > 0)
        ch.displayNumber = formatChannelNumber(ch.channelNumber);
    ch.sortOrder = parseBoundedInt(raw.value(QStringLiteral("sortOrder")), 0, 999999, 100);

    const QJsonValue visVal = raw.value(QStringLiteral("directoryVisibility"));
    if (visVal.isString() && !visVal.toString().trimmed().isEmpty()) {
        const QString v = visVal.toString().trimmed().toLower();
        ch.directoryVisibility = isValidVisibility(v) ? v : QStringLiteral("hidden");
    } else {
        ch.directoryVisibility = ch.branding.placeholder ? QStringLiteral("coming_soon") : QStringLiteral("public");
    }

    ch.status = sanitizeText(raw.value(QStringLiteral("status")).toString(), 32).toLower();
    if (ch.status.isEmpty())
        ch.status = QStringLiteral("active");
    ch.broadcasterDid = sanitizeText(raw.value(QStringLiteral("broadcasterDid")).toString(), 256);

    ch.hlsMasterUrl = resolvePublicHttpsUrl(raw.value(QStringLiteral("hlsMasterUrl")).toString(), ch.publicOrigin);
    if (ch.hlsMasterUrl.isEmpty())
        ch.hlsMasterUrl = ch.branding.streamOverrides.hlsMasterUrl;
    if (ch.hlsMasterUrl.isEmpty())
        ch.hlsMasterUrl = ch.publicOrigin + QStringLiteral("/api/hls/channel/master.m3u8");

    ch.hlsUrl = resolvePublicHttpsUrl(raw.value(QStringLiteral("hlsUrl")).toString(), ch.publicOrigin);
    if (ch.hlsUrl.isEmpty())
        ch.hlsUrl = ch.branding.streamOverrides.hlsUrl;

    ch.nowPlayingUrl = resolvePublicHttpsUrl(raw.value(QStringLiteral("nowPlayingUrl")).toString(), ch.publicOrigin);
    if (ch.nowPlayingUrl.isEmpty())
        ch.nowPlayingUrl = ch.branding.streamOverrides.nowPlayingUrl;
    if (ch.nowPlayingUrl.isEmpty())
        ch.nowPlayingUrl = ch.publicOrigin + QStringLiteral("/api/broadcasts/schedule/weekly/now-playing?source=mini-player");

    ch.tvGuideUrl = resolvePublicHttpsUrl(raw.value(QStringLiteral("tvGuideUrl")).toString(), ch.publicOrigin);
    if (ch.tvGuideUrl.isEmpty())
        ch.tvGuideUrl = ch.branding.streamOverrides.tvGuideUrl;
    if (ch.tvGuideUrl.isEmpty())
        ch.tvGuideUrl = ch.publicOrigin + QStringLiteral("/tv-guide");

    ch.isFeatured = raw.value(QStringLiteral("isFeatured")).toBool(false) || ch.branding.isFeatured;
    ch.featuredRank = parseBoundedInt(raw.value(QStringLiteral("featuredRank")), 1, kMaxFeaturedChannels, 0);
    if (ch.featuredRank == 0)
        ch.featuredRank = ch.branding.featuredRank;
    ch.featuredBadge = sanitizeText(raw.value(QStringLiteral("featuredBadge")).toString(), 40);
    if (ch.featuredBadge.isEmpty())
        ch.featuredBadge = ch.branding.featuredBadge;

    ch.version = parseBoundedInt(raw.value(QStringLiteral("version")), 1, 9999, 1);
    ch.updatedAt = sanitizeText(raw.value(QStringLiteral("updatedAt")).toString(), 64);

    *out = ch;
    return true;
}

bool OcmeDirectoryClient::parseReservation(const QJsonObject &raw, OcmeChannelReservation *out) {
    if (!out)
        return false;
    const int num = parseBoundedInt(raw.value(QStringLiteral("channelNumber")), 1, 999999, 0);
    if (num <= 0)
        return false;
    OcmeChannelReservation r;
    r.channelNumber = num;
    r.slug = normalizeSlug(raw.value(QStringLiteral("slug")).toString());
    r.label = sanitizeText(raw.value(QStringLiteral("label")).toString(), 120);
    r.reason = sanitizeText(raw.value(QStringLiteral("reason")).toString(), 240);
    r.reservedFor = sanitizeText(raw.value(QStringLiteral("reservedFor")).toString(), 120);
    r.status = sanitizeText(raw.value(QStringLiteral("status")).toString(), 32).toLower();
    const QJsonValue ca = raw.value(QStringLiteral("createdAt"));
    if (ca.isDouble())
        r.createdAt = QString::number(static_cast<qint64>(ca.toDouble()));
    else
        r.createdAt = sanitizeText(ca.toString(), 64);
    *out = r;
    return true;
}

OcmeDirectorySnapshot OcmeDirectoryClient::parseDirectoryResponse(const QByteArray &jsonBytes,
                                                                  const QString &responseEtag,
                                                                  const QString &headerRequestId) {
    OcmeDirectorySnapshot snap;
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        snap.error = QStringLiteral("Invalid OCME directory JSON");
        return snap;
    }
    QJsonObject obj = doc.object();
    if (obj.value(QStringLiteral("data")).isObject())
        obj = obj.value(QStringLiteral("data")).toObject();

    const QJsonArray channelsArr = obj.value(QStringLiteral("channels")).toArray();
    if (channelsArr.isEmpty() && !obj.contains(QStringLiteral("channels"))) {
        snap.error = QStringLiteral("Missing channels array");
        return snap;
    }

    QList<OcmeChannel> parsedChannels;
    parsedChannels.reserve(qMin(static_cast<int>(channelsArr.size()), 128));
    for (const QJsonValue &v : channelsArr) {
        if (parsedChannels.size() >= 128)
            break;
        if (!v.isObject())
            continue;
        OcmeChannel ch;
        if (parseChannel(v.toObject(), &ch))
            parsedChannels.append(ch);
    }
    std::sort(parsedChannels.begin(), parsedChannels.end(), compareChannels);

    QList<OcmeChannelReservation> parsedReservations;
    const QJsonArray resArr = obj.value(QStringLiteral("reservations")).toArray();
    for (const QJsonValue &v : resArr) {
        if (parsedReservations.size() >= 64)
            break;
        if (!v.isObject())
            continue;
        OcmeChannelReservation r;
        if (parseReservation(v.toObject(), &r))
            parsedReservations.append(r);
    }

    snap.success = true;
    snap.channels = parsedChannels;
    snap.reservations = parsedReservations;
    snap.etag = sanitizeEtag(responseEtag);
    snap.generatedAt = sanitizeText(obj.value(QStringLiteral("generatedAt")).toString(), 64);
    snap.requestId = sanitizeText(obj.value(QStringLiteral("requestId")).toString(), 128);
    if (snap.requestId.isEmpty())
        snap.requestId = sanitizeText(headerRequestId, 128);
    snap.fetchedAtMs = QDateTime::currentMSecsSinceEpoch();
    return snap;
}

OcmeChannel OcmeDirectoryClient::fallbackFlagshipChannel() {
    OcmeChannel ch;
    ch.id = QStringLiteral("mvc-live");
    ch.name = QStringLiteral("The AI Music Video Channel");
    ch.shortName = QStringLiteral("MVC");
    ch.slug = QStringLiteral("aimvc");
    ch.tagline = QStringLiteral("Where Human Creativity Meets AI Technology");
    ch.channelNumber = 1;
    ch.displayNumber = QStringLiteral("CH 01");
    ch.sortOrder = 1;
    ch.directoryVisibility = QStringLiteral("public");
    ch.status = QStringLiteral("active");
    ch.publicOrigin = QStringLiteral("https://www.musicvideochannel.ai");
    ch.url = ch.publicOrigin;
    ch.hlsMasterUrl = QStringLiteral("https://www.musicvideochannel.ai/api/hls/channel/master.m3u8");
    ch.nowPlayingUrl = QStringLiteral("https://www.musicvideochannel.ai/api/broadcasts/schedule/weekly/now-playing?source=mini-player");
    ch.tvGuideUrl = QStringLiteral("https://www.musicvideochannel.ai/tv-guide");
    ch.isFeatured = true;
    ch.featuredRank = 1;
    ch.featuredBadge = QStringLiteral("FLAGSHIP");
    ch.branding.accentColor = QStringLiteral("#8b5cf6");
    return ch;
}

bool OcmeDirectoryClient::loadFromDiskCacheOrFallback() {
    bool loadedCache = false;
    if (!m_cacheFilePath.isEmpty()) {
        const QByteArray pathBytes = QFile::encodeName(m_cacheFilePath);
        const int fd = ::open(pathBytes.constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd >= 0) {
            struct stat st{};
            if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0
                && st.st_size <= kMaxCacheFileBytes) {
                QFile f;
                if (f.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
                    const QByteArray raw = f.read(kMaxCacheFileBytes + 1);
                    if (raw.size() <= kMaxCacheFileBytes) {
                        const QJsonObject root = QJsonDocument::fromJson(raw).object();
                        const QString cachedEndpoint = root.value(QStringLiteral("endpoint")).toString().trimmed();
                        if (root.value(QStringLiteral("version")).toInt() == 1 && !cachedEndpoint.isEmpty()
                            && cachedEndpoint == resolvedEndpointUrl(true)) {
                            OcmeDirectorySnapshot snap = parseDirectoryResponse(
                                raw, root.value(QStringLiteral("etag")).toString(), {});
                            if (snap.success && !snap.channels.isEmpty()) {
                                snap.fromCache = true;
                                snap.fetchedAtMs = static_cast<qint64>(root.value(QStringLiteral("fetchedAtMs")).toDouble(0));
                                m_snapshot = snap;
                                loadedCache = true;
                            }
                        }
                    }
                } else {
                    ::close(fd);
                }
            } else {
                ::close(fd);
            }
        }
    }

    if (!loadedCache) {
        m_snapshot = OcmeDirectorySnapshot{};
        m_snapshot.success = true;
        m_snapshot.fromCache = true;
        m_snapshot.channels.append(fallbackFlagshipChannel());
    }
    return loadedCache;
}

void OcmeDirectoryClient::fetchAsync(bool includeComingSoon) {
    if (!m_nam)
        return;
    const QString endpoint = resolvedEndpointUrl(includeComingSoon);
    const QString safeUrl = normalizeHttpsUrl(endpoint);
    if (safeUrl.isEmpty())
        return;

    if (m_activeReply) {
        m_activeReply->disconnect(this);
        m_activeReply->abort();
        m_activeReply->deleteLater();
        m_activeReply.clear();
    }

    ++m_fetchGen;
    m_inFlight = true;
    emit fetchStateChanged();
    startFetchHop(QUrl(safeUrl), m_snapshot.etag, kMaxRedirects, m_fetchGen);
}

void OcmeDirectoryClient::startFetchHop(const QUrl &url, const QString &ifNoneMatch, int redirectsRemaining, int gen) {
    if (!m_nam || gen != m_fetchGen)
        return;

    const QString host = url.host();
    QPointer<OcmeDirectoryClient> guard(this);
    QHostInfo::lookupHost(host, this, [guard, url, ifNoneMatch, redirectsRemaining, gen](const QHostInfo &info) {
        if (!guard || gen != guard->m_fetchGen || !guard->m_nam)
            return;
        const QList<QHostAddress> addrs = info.addresses();
        if (info.error() != QHostInfo::NoError || addrs.isEmpty()) {
            guard->m_inFlight = false;
            emit guard->fetchStateChanged();
            guard->m_snapshot.stale = true;
            guard->m_snapshot.error = QStringLiteral("OCME directory DNS resolution failed");
            emit guard->directoryUpdated(false, guard->m_snapshot.fromCache, true);
            return;
        }
        for (const QHostAddress &a : addrs) {
            if (!isGlobalIpAddress(a)) {
                guard->m_inFlight = false;
                emit guard->fetchStateChanged();
                guard->m_snapshot.stale = true;
                guard->m_snapshot.error = QStringLiteral("Blocked non-global DNS target for OCME directory");
                emit guard->directoryUpdated(false, guard->m_snapshot.fromCache, true);
                return;
            }
        }

        QNetworkRequest req(url);
        req.setTransferTimeout(kRequestTimeoutMs);
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("OmarchyRocks/2.4.1"));
        req.setRawHeader("Accept", "application/json");
        const QString cleanEtag = sanitizeEtag(ifNoneMatch);
        if (!cleanEtag.isEmpty())
            req.setRawHeader("If-None-Match", cleanEtag.toUtf8());

        QNetworkReply *reply = guard->m_nam->get(req);
        guard->m_activeReply = reply;

        auto buffer = std::make_shared<QByteArray>();
        auto oversized = std::make_shared<bool>(false);

        connect(reply, &QNetworkReply::downloadProgress, guard, [reply, oversized](qint64 received, qint64 total) {
            if (received > kMaxResponseBytes || total > kMaxResponseBytes) {
                *oversized = true;
                reply->abort();
            }
        });
        connect(reply, &QNetworkReply::readyRead, guard, [reply, buffer, oversized]() {
            if (*oversized)
                return;
            const QByteArray chunk = reply->readAll();
            if (buffer->size() + chunk.size() > kMaxResponseBytes) {
                *oversized = true;
                reply->abort();
                return;
            }
            buffer->append(chunk);
        });

        connect(reply, &QNetworkReply::finished, guard,
                [guard, reply, url, cleanEtag, redirectsRemaining, gen, buffer, oversized]() {
                    reply->deleteLater();
                    if (!guard)
                        return;
                    if (guard->m_activeReply == reply)
                        guard->m_activeReply.clear();
                    if (gen != guard->m_fetchGen)
                        return;

                    const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();

                    if ((httpStatus == 301 || httpStatus == 302 || httpStatus == 303 || httpStatus == 307
                         || httpStatus == 308)
                        && redirectsRemaining > 0) {
                        const QUrl redirAttr = reply->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl();
                        const QUrl resolved = url.resolved(redirAttr);
                        const QString safeNext = normalizeHttpsUrl(resolved.toString(QUrl::FullyEncoded));
                        if (!safeNext.isEmpty()) {
                            const bool sameOrigin =
                                normalizeHttpsOrigin(url.toString()) == normalizeHttpsOrigin(safeNext);
                            guard->startFetchHop(QUrl(safeNext), sameOrigin ? cleanEtag : QString(),
                                                 redirectsRemaining - 1, gen);
                            return;
                        }
                    }

                    guard->m_inFlight = false;
                    emit guard->fetchStateChanged();

                    if (*oversized) {
                        guard->m_snapshot.stale = true;
                        guard->m_snapshot.error = QStringLiteral("OCME directory response exceeded 512 KB cap");
                        emit guard->directoryUpdated(false, guard->m_snapshot.fromCache, true);
                        return;
                    }

                    if (httpStatus == 304) {
                        const QString newEtag = sanitizeEtag(QString::fromUtf8(reply->rawHeader("ETag")));
                        if (!newEtag.isEmpty())
                            guard->m_snapshot.etag = newEtag;
                        guard->m_snapshot.fetchedAtMs = QDateTime::currentMSecsSinceEpoch();
                        guard->m_snapshot.notModified = true;
                        guard->m_snapshot.fromCache = false;
                        guard->m_snapshot.stale = false;
                        guard->m_snapshot.error.clear();
                        guard->saveToDiskCache();
                        emit guard->directoryUpdated(false, false, false);
                        return;
                    }

                    if (reply->error() != QNetworkReply::NoError || httpStatus < 200 || httpStatus >= 300) {
                        guard->m_snapshot.stale = true;
                        guard->m_snapshot.error = reply->errorString();
                        emit guard->directoryUpdated(false, guard->m_snapshot.fromCache, true);
                        return;
                    }

                    const QByteArray tail = reply->readAll();
                    if (buffer->size() + tail.size() > kMaxResponseBytes) {
                        guard->m_snapshot.stale = true;
                        guard->m_snapshot.error = QStringLiteral("OCME directory response exceeded 512 KB cap");
                        emit guard->directoryUpdated(false, guard->m_snapshot.fromCache, true);
                        return;
                    }
                    buffer->append(tail);

                    const QString etag = sanitizeEtag(QString::fromUtf8(reply->rawHeader("ETag")));
                    const QString reqId = QString::fromUtf8(reply->rawHeader("X-Request-Id"));
                    OcmeDirectorySnapshot next = parseDirectoryResponse(*buffer, etag, reqId);
                    if (!next.success || next.channels.isEmpty()) {
                        guard->m_snapshot.stale = true;
                        guard->m_snapshot.error =
                            next.error.isEmpty() ? QStringLiteral("Empty OCME channel directory") : next.error;
                        emit guard->directoryUpdated(false, guard->m_snapshot.fromCache, true);
                        return;
                    }

                    const bool changed = !channelsEqual(guard->m_snapshot.channels, next.channels);
                    guard->m_snapshot = next;
                    guard->saveToDiskCache();
                    emit guard->directoryUpdated(changed, false, false);
                });
    });
}

const OcmeChannel *OcmeDirectoryClient::findByLocalId(const QString &localOrOcmeId) const {
    const QString key = localOrOcmeId.trimmed();
    if (key.isEmpty())
        return nullptr;
    for (const OcmeChannel &ch : m_snapshot.channels) {
        if (ch.canonicalLocalChannelId() == key || ch.id == key
            || (!ch.slug.isEmpty() && ch.slug.compare(key, Qt::CaseInsensitive) == 0)
            || (!ch.displayNumber.isEmpty() && ch.displayNumber.compare(key, Qt::CaseInsensitive) == 0)) {
            return &ch;
        }
    }
    return nullptr;
}

QList<OcmeChannel> OcmeDirectoryClient::featuredChannels() const {
    QList<OcmeChannel> out;
    for (const OcmeChannel &ch : m_snapshot.channels) {
        if (!(ch.isFeatured || ch.branding.isFeatured))
            continue;
        if (ch.directoryVisibility == QStringLiteral("hidden")
            || ch.directoryVisibility == QStringLiteral("unlisted")) {
            continue;
        }
        if (isInactiveStatus(ch.status))
            continue;
        out.append(ch);
    }
    std::sort(out.begin(), out.end(), [](const OcmeChannel &a, const OcmeChannel &b) {
        const int ra = a.featuredRank > 0 ? a.featuredRank : INT_MAX;
        const int rb = b.featuredRank > 0 ? b.featuredRank : INT_MAX;
        if (ra != rb)
            return ra < rb;
        return compareChannels(a, b);
    });
    if (out.size() > kMaxFeaturedChannels)
        out = out.mid(0, kMaxFeaturedChannels);
    return out;
}

QJsonObject OcmeDirectoryClient::serializeChannel(const OcmeChannel &ch) {
    QJsonObject brand;
    if (!ch.branding.displayName.isEmpty())
        brand.insert(QStringLiteral("displayName"), ch.branding.displayName);
    if (!ch.branding.shortName.isEmpty())
        brand.insert(QStringLiteral("shortName"), ch.branding.shortName);
    if (!ch.branding.tagline.isEmpty())
        brand.insert(QStringLiteral("tagline"), ch.branding.tagline);
    if (ch.branding.hasIsFeatured)
        brand.insert(QStringLiteral("isFeatured"), ch.branding.isFeatured);
    if (ch.branding.featuredRank > 0)
        brand.insert(QStringLiteral("featuredRank"), ch.branding.featuredRank);
    if (!ch.branding.featuredBadge.isEmpty())
        brand.insert(QStringLiteral("featuredBadge"), ch.branding.featuredBadge);
    if (!ch.branding.logoUrl.isEmpty())
        brand.insert(QStringLiteral("logoUrl"), ch.branding.logoUrl);
    if (!ch.branding.posterUrl.isEmpty())
        brand.insert(QStringLiteral("posterUrl"), ch.branding.posterUrl);
    if (!ch.branding.accentColor.isEmpty())
        brand.insert(QStringLiteral("accentColor"), ch.branding.accentColor);
    if (ch.branding.placeholder)
        brand.insert(QStringLiteral("placeholder"), true);

    QJsonObject obj;
    obj.insert(QStringLiteral("id"), ch.id);
    obj.insert(QStringLiteral("name"), ch.name);
    if (!ch.shortName.isEmpty())
        obj.insert(QStringLiteral("shortName"), ch.shortName);
    if (!ch.slug.isEmpty())
        obj.insert(QStringLiteral("slug"), ch.slug);
    obj.insert(QStringLiteral("tagline"), ch.tagline);
    if (!ch.description.isEmpty())
        obj.insert(QStringLiteral("description"), ch.description);
    if (ch.channelNumber > 0)
        obj.insert(QStringLiteral("channelNumber"), ch.channelNumber);
    if (!ch.displayNumber.isEmpty())
        obj.insert(QStringLiteral("displayNumber"), ch.displayNumber);
    obj.insert(QStringLiteral("sortOrder"), ch.sortOrder);
    obj.insert(QStringLiteral("directoryVisibility"), ch.directoryVisibility);
    obj.insert(QStringLiteral("status"), ch.status);
    obj.insert(QStringLiteral("url"), ch.url);
    obj.insert(QStringLiteral("publicOrigin"), ch.publicOrigin);
    if (!ch.broadcasterDid.isEmpty())
        obj.insert(QStringLiteral("broadcasterDid"), ch.broadcasterDid);
    if (!ch.hlsUrl.isEmpty())
        obj.insert(QStringLiteral("hlsUrl"), ch.hlsUrl);
    obj.insert(QStringLiteral("hlsMasterUrl"), ch.hlsMasterUrl);
    obj.insert(QStringLiteral("nowPlayingUrl"), ch.nowPlayingUrl);
    obj.insert(QStringLiteral("tvGuideUrl"), ch.tvGuideUrl);
    obj.insert(QStringLiteral("isFeatured"), ch.isFeatured);
    if (ch.featuredRank > 0)
        obj.insert(QStringLiteral("featuredRank"), ch.featuredRank);
    if (!ch.featuredBadge.isEmpty())
        obj.insert(QStringLiteral("featuredBadge"), ch.featuredBadge);
    obj.insert(QStringLiteral("branding"), brand);
    obj.insert(QStringLiteral("version"), ch.version);
    if (!ch.updatedAt.isEmpty())
        obj.insert(QStringLiteral("updatedAt"), ch.updatedAt);
    return obj;
}

QJsonObject OcmeDirectoryClient::serializeReservation(const OcmeChannelReservation &r) {
    QJsonObject obj;
    obj.insert(QStringLiteral("channelNumber"), r.channelNumber);
    if (!r.slug.isEmpty())
        obj.insert(QStringLiteral("slug"), r.slug);
    if (!r.label.isEmpty())
        obj.insert(QStringLiteral("label"), r.label);
    if (!r.reason.isEmpty())
        obj.insert(QStringLiteral("reason"), r.reason);
    if (!r.reservedFor.isEmpty())
        obj.insert(QStringLiteral("reservedFor"), r.reservedFor);
    if (!r.status.isEmpty())
        obj.insert(QStringLiteral("status"), r.status);
    if (!r.createdAt.isEmpty())
        obj.insert(QStringLiteral("createdAt"), r.createdAt);
    return obj;
}

bool OcmeDirectoryClient::saveToDiskCache() const {
    if (m_cacheFilePath.isEmpty() || m_snapshot.channels.isEmpty())
        return false;
    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    root.insert(QStringLiteral("endpoint"), resolvedEndpointUrl(true));
    root.insert(QStringLiteral("etag"), m_snapshot.etag);
    root.insert(QStringLiteral("generatedAt"), m_snapshot.generatedAt);
    root.insert(QStringLiteral("fetchedAtMs"), static_cast<double>(m_snapshot.fetchedAtMs));

    QJsonArray chArr;
    for (const OcmeChannel &ch : m_snapshot.channels)
        chArr.append(serializeChannel(ch));
    root.insert(QStringLiteral("channels"), chArr);

    QJsonArray resArr;
    for (const OcmeChannelReservation &r : m_snapshot.reservations)
        resArr.append(serializeReservation(r));
    root.insert(QStringLiteral("reservations"), resArr);

    const QByteArray bytes = QJsonDocument(root).toJson(QJsonDocument::Compact);
    return omarchy::fs::writeAtomicFile(m_cacheFilePath, bytes, /*ownerOnly=*/true);
}

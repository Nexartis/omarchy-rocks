#include "cast/cast_protocols.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>
#include <QXmlStreamReader>
#include <QtEndian>

QVariantMap CastDevice::toVariantMap() const {
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("name"), name},
        {QStringLiteral("protocol"), protocol},
        {QStringLiteral("badge"), badge},
        {QStringLiteral("host"), host},
        {QStringLiteral("port"), port},
        {QStringLiteral("model"), model},
        {QStringLiteral("requiresAirPlay2Pairing"), requiresAirPlay2Pairing},
    };
}

namespace {

QString unescapeAvahiField(const QString &raw) {
    // Avahi `-p` escapes non-ASCII and spaces as decimal `\ddd` (e.g. `\032`, `\226\128\153`).
    QByteArray out;
    const QByteArray bytes = raw.toUtf8();
    for (qsizetype i = 0; i < bytes.size(); ++i) {
        if (bytes[i] == '\\' && i + 3 < bytes.size()
            && bytes[i + 1] >= '0' && bytes[i + 1] <= '9'
            && bytes[i + 2] >= '0' && bytes[i + 2] <= '9'
            && bytes[i + 3] >= '0' && bytes[i + 3] <= '9') {
            const int val = (bytes[i + 1] - '0') * 100 + (bytes[i + 2] - '0') * 10 + (bytes[i + 3] - '0');
            if (val >= 0 && val <= 255) {
                out.append(static_cast<char>(val));
                i += 3;
                continue;
            }
        }
        out.append(bytes[i]);
    }
    return QString::fromUtf8(out).trimmed();
}

QMap<QString, QString> parseAvahiTxt(const QString &txtField) {
    QMap<QString, QString> out;
    static const QRegularExpression re(QStringLiteral("\"([^\"]+)\""));
    auto it = re.globalMatch(txtField);
    while (it.hasNext()) {
        const QString kv = unescapeAvahiField(it.next().captured(1));
        const qsizetype eq = kv.indexOf(QLatin1Char('='));
        if (eq > 0)
            out.insert(kv.left(eq).trimmed(), kv.mid(eq + 1).trimmed());
    }
    return out;
}

void appendVarint(QByteArray &buf, quint64 v) {
    while (v >= 0x80) {
        buf.append(static_cast<char>((v & 0x7f) | 0x80));
        v >>= 7;
    }
    buf.append(static_cast<char>(v));
}

bool readVarint(const QByteArray &buf, qsizetype &pos, quint64 &out) {
    out = 0;
    int shift = 0;
    while (pos < buf.size() && shift < 64) {
        const auto byte = static_cast<quint8>(buf.at(pos++));
        out |= static_cast<quint64>(byte & 0x7f) << shift;
        if ((byte & 0x80) == 0)
            return true;
        shift += 7;
    }
    return false;
}

void appendProtoString(QByteArray &buf, int fieldNum, const QByteArray &val) {
    appendVarint(buf, static_cast<quint64>((fieldNum << 3) | 2));
    appendVarint(buf, static_cast<quint64>(val.size()));
    buf.append(val);
}

void appendProtoVarint(QByteArray &buf, int fieldNum, quint64 val) {
    appendVarint(buf, static_cast<quint64>((fieldNum << 3) | 0));
    appendVarint(buf, val);
}

} // namespace

namespace CastProtocols {

QList<CastDevice> parseAvahiBrowseOutput(const QByteArray &raw) {
    QList<CastDevice> out;
    QSet<QString> seen;

    const QStringList lines = QString::fromUtf8(raw).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (const QString &line : lines) {
        // Resolved avahi-browse `-rtp` lines begin with '=':
        // =;iface;IPv4;Name;Type;Domain;Hostname;Address;Port;TXT
        if (!line.startsWith(QStringLiteral("=")))
            continue;
        const QStringList parts = line.split(QLatin1Char(';'));
        if (parts.size() < 9)
            continue;
        const QString protoFam = parts.at(2).trimmed();
        if (protoFam != QStringLiteral("IPv4"))
            continue; // Prefer IPv4 addresses for universal TV/socket compatibility

        const QString rawName = unescapeAvahiField(parts.at(3));
        const QString svcType = parts.at(4).trimmed();
        const QString address = parts.at(7).trimmed();
        const int port = parts.at(8).toInt();
        const QString txtRaw = parts.size() >= 10 ? parts.mid(9).join(QLatin1Char(';')) : QString();
        const QMap<QString, QString> txt = parseAvahiTxt(txtRaw);

        if (address.isEmpty() || port <= 0)
            continue;

        CastDevice dev;
        dev.host = address;
        dev.port = port;

        const QString svcLow = svcType.toLower();
        if (svcLow.contains(QStringLiteral("googlecast")) || svcLow.contains(QStringLiteral("google cast"))) {
            dev.protocol = QStringLiteral("chromecast");
            dev.badge = QStringLiteral("CAST");
            dev.name = txt.value(QStringLiteral("fn"), rawName);
            dev.model = txt.value(QStringLiteral("md"), QStringLiteral("Chromecast"));
            dev.id = QStringLiteral("cast-%1-%2").arg(address).arg(port);
        } else if (svcLow.contains(QStringLiteral("airplay"))) {
            dev.protocol = QStringLiteral("airplay");
            dev.badge = QStringLiteral("AIRPLAY");
            dev.name = rawName;
            dev.model = txt.value(QStringLiteral("model"), QStringLiteral("AirPlay Receiver"));
            // AirPlay 2 receivers advertise `acl` or `features` with HAP pairing bits (`pi` / `pk`).
            dev.requiresAirPlay2Pairing = txt.contains(QStringLiteral("pk")) || txt.contains(QStringLiteral("pi"));
            dev.id = QStringLiteral("airplay-%1-%2").arg(address).arg(port);
        } else if (svcLow.contains(QStringLiteral("xbmc")) || svcLow.contains(QStringLiteral("kodi"))) {
            dev.protocol = QStringLiteral("kodi");
            dev.badge = QStringLiteral("KODI");
            dev.name = rawName;
            dev.model = QStringLiteral("Kodi Media Center");
            dev.id = QStringLiteral("kodi-%1-%2").arg(address).arg(port);
        } else {
            continue;
        }

        if (seen.contains(dev.id))
            continue;
        seen.insert(dev.id);
        out.append(dev);
    }
    return out;
}

QByteArray buildSsdpSearchDatagram(const QString &searchTarget) {
    return QStringLiteral(
               "M-SEARCH * HTTP/1.1\r\n"
               "HOST: 239.255.255.250:1900\r\n"
               "MAN: \"ssdp:discover\"\r\n"
               "MX: 2\r\n"
               "ST: %1\r\n"
               "USER-AGENT: Linux/6.0 UPnP/1.1 OmarchyRocks/2.4.1\r\n"
               "\r\n")
        .arg(searchTarget)
        .toUtf8();
}

bool parseSsdpResponse(const QByteArray &datagram, QString *outLocation, QString *outUsn, QString *outServer) {
    const QString text = QString::fromUtf8(datagram);
    if (!text.startsWith(QStringLiteral("HTTP/1."), Qt::CaseInsensitive))
        return false;
    QString loc, usn, srv;
    for (const QString &rawLine : text.split(QRegularExpression(QStringLiteral("\r?\n")), Qt::SkipEmptyParts)) {
        const qsizetype colon = rawLine.indexOf(QLatin1Char(':'));
        if (colon <= 0)
            continue;
        const QString key = rawLine.left(colon).trimmed().toLower();
        const QString val = rawLine.mid(colon + 1).trimmed();
        if (key == QStringLiteral("location"))
            loc = val;
        else if (key == QStringLiteral("usn"))
            usn = val;
        else if (key == QStringLiteral("server"))
            srv = val;
    }
    if (loc.isEmpty())
        return false;
    if (outLocation)
        *outLocation = loc;
    if (outUsn)
        *outUsn = usn;
    if (outServer)
        *outServer = srv;
    return true;
}

bool parseUpnpDeviceDescription(const QByteArray &xmlBytes, const QUrl &baseLocation, CastDevice *outDevice) {
    if (!outDevice || xmlBytes.isEmpty())
        return false;

    QXmlStreamReader xml(xmlBytes);
    QString friendlyName;
    QString modelName;
    QString manufacturer;
    QString avTransportControl;

    bool inService = false;
    QString curServiceType;
    QString curControlUrl;

    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isStartElement()) {
            const QString tag = xml.name().toString();
            if (tag == QStringLiteral("friendlyName") && friendlyName.isEmpty()) {
                friendlyName = xml.readElementText().trimmed();
            } else if (tag == QStringLiteral("modelName") && modelName.isEmpty()) {
                modelName = xml.readElementText().trimmed();
            } else if (tag == QStringLiteral("manufacturer") && manufacturer.isEmpty()) {
                manufacturer = xml.readElementText().trimmed();
            } else if (tag == QStringLiteral("service")) {
                inService = true;
                curServiceType.clear();
                curControlUrl.clear();
            } else if (inService && tag == QStringLiteral("serviceType")) {
                curServiceType = xml.readElementText().trimmed();
            } else if (inService && tag == QStringLiteral("controlURL")) {
                curControlUrl = xml.readElementText().trimmed();
            }
        } else if (xml.isEndElement() && xml.name() == QStringLiteral("service")) {
            if (curServiceType.contains(QStringLiteral("AVTransport"), Qt::CaseInsensitive)
                && !curControlUrl.isEmpty() && avTransportControl.isEmpty()) {
                avTransportControl = curControlUrl;
            }
            inService = false;
        }
    }

    if (avTransportControl.isEmpty())
        return false;

    const QUrl resolvedControl = baseLocation.resolved(QUrl(avTransportControl));
    if (!resolvedControl.isValid()
        || (resolvedControl.scheme().toLower() != QStringLiteral("http")
            && resolvedControl.scheme().toLower() != QStringLiteral("https"))
        || resolvedControl.host().compare(baseLocation.host(), Qt::CaseInsensitive) != 0)
        return false;

    outDevice->protocol = QStringLiteral("dlna");
    outDevice->badge = QStringLiteral("DLNA");
    outDevice->name = friendlyName.isEmpty() ? baseLocation.host() : friendlyName;
    outDevice->model = !modelName.isEmpty() ? modelName : (!manufacturer.isEmpty() ? manufacturer : QStringLiteral("DLNA TV"));
    outDevice->host = baseLocation.host();
    outDevice->port = baseLocation.port(80);
    outDevice->locationUrl = baseLocation.toString();
    outDevice->controlUrl = resolvedControl.toString();
    outDevice->id = QStringLiteral("dlna-%1-%2").arg(outDevice->host).arg(outDevice->port);
    return true;
}

QString xmlEscape(const QString &raw) {
    QString out;
    out.reserve(raw.size() + 16);
    for (QChar c : raw) {
        switch (c.unicode()) {
        case '&': out += QStringLiteral("&amp;"); break;
        case '<': out += QStringLiteral("&lt;"); break;
        case '>': out += QStringLiteral("&gt;"); break;
        case '"': out += QStringLiteral("&quot;"); break;
        case '\'': out += QStringLiteral("&apos;"); break;
        default: out += c; break;
        }
    }
    return out;
}

QString mimeTypeForMediaUrl(const QString &url, bool isLive) {
    const QString low = url.toLower();
    if (low.contains(QStringLiteral(".m3u8")) || isLive)
        return QStringLiteral("application/vnd.apple.mpegurl");
    if (low.contains(QStringLiteral(".webm")))
        return QStringLiteral("video/webm");
    if (low.contains(QStringLiteral(".mkv")))
        return QStringLiteral("video/x-matroska");
    if (low.contains(QStringLiteral(".ts")))
        return QStringLiteral("video/mp2t");
    return QStringLiteral("video/mp4");
}

QByteArray buildDlnaSetUriSoap(const QString &mediaUrl, const QString &title, bool isLive) {
    const QString mime = mimeTypeForMediaUrl(mediaUrl, isLive);
    const QString didl = QStringLiteral(
                             "<DIDL-Lite xmlns=\"urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/\" "
                             "xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
                             "xmlns:upnp=\"urn:schemas-upnp-org:metadata-1-0/upnp/\">"
                             "<item id=\"0\" parentID=\"-1\" restricted=\"1\">"
                             "<dc:title>%1</dc:title>"
                             "<upnp:class>object.item.videoItem</upnp:class>"
                             "<res protocolInfo=\"http-get:*:%2:*\">%3</res>"
                             "</item></DIDL-Lite>")
                             .arg(xmlEscape(title.isEmpty() ? QStringLiteral("Omarchy Rocks") : title),
                                  xmlEscape(mime),
                                  xmlEscape(mediaUrl));

    const QString soap = QStringLiteral(
                             "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                             "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                             "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
                             "<s:Body>"
                             "<u:SetAVTransportURI xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">"
                             "<InstanceID>0</InstanceID>"
                             "<CurrentURI>%1</CurrentURI>"
                             "<CurrentURIMetaData>%2</CurrentURIMetaData>"
                             "</u:SetAVTransportURI>"
                             "</s:Body></s:Envelope>")
                             .arg(xmlEscape(mediaUrl), xmlEscape(didl));
    return soap.toUtf8();
}

QByteArray buildDlnaPlaySoap() {
    return QByteArrayLiteral(
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
        "<s:Body><u:Play xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">"
        "<InstanceID>0</InstanceID><Speed>1</Speed>"
        "</u:Play></s:Body></s:Envelope>");
}

QByteArray buildDlnaPauseSoap() {
    return QByteArrayLiteral(
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
        "<s:Body><u:Pause xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">"
        "<InstanceID>0</InstanceID>"
        "</u:Pause></s:Body></s:Envelope>");
}

QByteArray buildDlnaStopSoap() {
    return QByteArrayLiteral(
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
        "<s:Body><u:Stop xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">"
        "<InstanceID>0</InstanceID>"
        "</u:Stop></s:Body></s:Envelope>");
}

QByteArray encodeCastV2Frame(const CastV2Message &msg) {
    // CastMessage protobuf schema:
    // 1: protocol_version (varint, 0 = CASTV2_1_0)
    // 2: source_id (string)
    // 3: destination_id (string)
    // 4: namespace (string)
    // 5: payload_type (varint, 0 = STRING)
    // 6: payload_utf8 (string)
    QByteArray body;
    appendProtoVarint(body, 1, 0);
    appendProtoString(body, 2, msg.sourceId.toUtf8());
    appendProtoString(body, 3, msg.destinationId.toUtf8());
    appendProtoString(body, 4, msg.ns.toUtf8());
    appendProtoVarint(body, 5, 0);
    appendProtoString(body, 6, msg.payloadUtf8.toUtf8());

    QByteArray frame(4, Qt::Uninitialized);
    qToBigEndian(static_cast<quint32>(body.size()), reinterpret_cast<uchar *>(frame.data()));
    frame.append(body);
    return frame;
}

bool decodeCastV2Message(const QByteArray &payload, CastV2Message *outMsg) {
    if (!outMsg || payload.isEmpty())
        return false;
    CastV2Message parsed;
    qsizetype pos = 0;
    while (pos < payload.size()) {
        quint64 key = 0;
        if (!readVarint(payload, pos, key))
            return false;
        const int field = static_cast<int>(key >> 3);
        const int wire = static_cast<int>(key & 0x7);
        if (wire == 0) {
            quint64 dummy = 0;
            if (!readVarint(payload, pos, dummy))
                return false;
        } else if (wire == 2) {
            quint64 len = 0;
            if (!readVarint(payload, pos, len) || pos + static_cast<qsizetype>(len) > payload.size())
                return false;
            const QByteArray val = payload.mid(pos, static_cast<qsizetype>(len));
            pos += static_cast<qsizetype>(len);
            if (field == 2)
                parsed.sourceId = QString::fromUtf8(val);
            else if (field == 3)
                parsed.destinationId = QString::fromUtf8(val);
            else if (field == 4)
                parsed.ns = QString::fromUtf8(val);
            else if (field == 6)
                parsed.payloadUtf8 = QString::fromUtf8(val);
        } else {
            return false;
        }
    }
    if (parsed.ns.isEmpty())
        return false;
    *outMsg = parsed;
    return true;
}

QList<CastDevice> parseHyprlandMonitorsJson(const QByteArray &jsonBytes) {
    QList<CastDevice> out;
    const QJsonDocument doc = QJsonDocument::fromJson(jsonBytes);
    if (!doc.isArray())
        return out;
    const QJsonArray arr = doc.array();
    if (arr.size() < 2)
        return out; // Only offer multi-monitor throw when 2+ displays are connected
    for (const QJsonValue &v : arr) {
        const QJsonObject m = v.toObject();
        const QString name = m.value(QStringLiteral("name")).toString();
        if (name.isEmpty())
            continue;
        const QString desc = m.value(QStringLiteral("description")).toString();
        const int w = m.value(QStringLiteral("width")).toInt();
        const int h = m.value(QStringLiteral("height")).toInt();
        CastDevice dev;
        dev.id = QStringLiteral("monitor-%1").arg(name);
        dev.name = desc.isEmpty() ? name : QStringLiteral("%1 (%2)").arg(name, desc.left(28));
        dev.protocol = QStringLiteral("monitor");
        dev.badge = QStringLiteral("HDMI");
        dev.host = name;
        dev.model = (w > 0 && h > 0) ? QStringLiteral("%1×%2").arg(w).arg(h) : QStringLiteral("Hyprland Display");
        out.append(dev);
    }
    return out;
}

} // namespace CastProtocols
